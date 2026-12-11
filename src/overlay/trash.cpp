// Trash, eviction and protect=: the translation of src/overlay.rs lines 519-1027 (trash_plan ..
// protected_inode), 5665-5961 (KeepKind .. trash_consume_expired) and the protect walker
// (protect_match, protect_walk, 6036-6080). The classifier half (5962-6661) is
// src/overlay/trash_git.cpp.
//
// C++: this file is INCLUDED, not compiled, by the unit that defines the OverlayFs methods (the
// Rust module has one `impl OverlayFs` block shared by every overlay file; ovcore owns that unit).
// Standalone build (the unit tests, before ovcore publishes overlay.hpp): -DOVL_TRASH_STANDALONE
// pulls standalone/trash_compat.hpp, a temporary shim deleted at merge.
#ifdef OVL_TRASH_STANDALONE
#include "trash_compat.hpp"
#else
#include "overlay.hpp"
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

#include "error.hpp"
#include "fuse/fuse.hpp"
#include "layer.hpp"
#include "log.hpp"
#include "node.hpp"
#include "sync.hpp"
#include "sys/dir.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "util.hpp"

namespace ovl {

// C++: the std::fs calls with no sys wrapper (sysb owns the syscalls, not these conveniences;
// message of 2026-12-11). They are Rust std::fs operations: create_dir_all, remove_dir_all,
// read (a whole file), append (OpenOptions create+append), sync_all on a directory, read_dir of
// names, symlink, exists.

/// Errno of a wrapper's FsError.
static int errno_of(const FsError &e) { return e.err; }

/// Rust std::fs::create_dir_all: every missing component (mkdirat, EEXIST tolerated), stopping at
/// the first other failure.
static std::expected<void, int> create_dir_all(std::string_view path) {
    std::string seen;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t slash = path.find('/', i);
        const std::size_t end = slash == std::string_view::npos ? path.size() : slash;
        seen.assign(path.substr(0, end));
        if (!seen.empty()) {
            (void)sys::mkdirat(AT_FDCWD, seen, 0777);
            const int e = errno;
            if (e != 0 && e != EEXIST) {
                auto st = sys::fstatat(AT_FDCWD, seen, AT_SYMLINK_NOFOLLOW);
                if (!st || !S_ISDIR(st->st_mode)) {
                    return std::unexpected(e);
                }
            }
        }
        if (slash == std::string_view::npos) {
            break;
        }
        i = slash + 1;
    }
    return {};
}

/// Rust std::fs::remove_dir_all: children first, then the directory (as remove_tree).
static std::expected<void, int> remove_tree(std::string_view path) {
    auto st = sys::fstatat(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW);
    if (!st) {
        return std::unexpected(errno_of(st.error()));
    }
    if (!S_ISDIR(st->st_mode)) {
        auto r = sys::unlinkat(AT_FDCWD, path, 0);
        return r ? std::expected<void, int>{} : std::unexpected(errno_of(r.error()));
    }
    auto d = sys::DirStream::from_raw_fd(sys::open_trusted(path, O_RDONLY | O_DIRECTORY, 0)
                                             .transform([](sys::UniqueFd fd) { return fd.into_raw(); })
                                             .value_or(-1));
    if (!d) {
        return std::unexpected(errno_of(d.error()));
    }
    const std::string base(path);
    while (const auto e = d->next_entry()) {
        if (e->name == "." || e->name == "..") {
            continue;
        }
        if (auto r = remove_tree(base + "/" + e->name); !r) {
            return r;
        }
    }
    auto r = sys::unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
    return r ? std::expected<void, int>{} : std::unexpected(errno_of(r.error()));
}

/// Rust std::fs::read (the whole file, bytes).
static std::expected<std::string, int> read_file(std::string_view path) {
    auto fd = sys::open_trusted(path, O_RDONLY, 0);
    if (!fd) {
        return std::unexpected(errno_of(fd.error()));
    }
    std::string out;
    char buf[4096];
    for (;;) {
        auto n = sys::read(fd->as_raw_fd(), reinterpret_cast<uint8_t *>(buf), sizeof buf);
        if (!n) {
            return std::unexpected(errno_of(n.error()));
        }
        if (*n == 0) {
            break;
        }
        out.append(buf, *n);
    }
    return out;
}

/// std::fs::OpenOptions::new().create(true).append(true).open(PATH), then write BYTES in full.
static std::expected<void, int> append_file(std::string_view path, std::string_view bytes) {
    auto fd = sys::open_trusted(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (!fd) {
        return std::unexpected(errno_of(fd.error()));
    }
    std::size_t done = 0;
    while (done < bytes.size()) {
        auto w = sys::write(fd->as_raw_fd(), reinterpret_cast<const uint8_t *>(bytes.data() + done),
                            bytes.size() - done);
        if (!w) {
            return std::unexpected(errno_of(w.error()));
        }
        done += *w;
    }
    return {};
}

/// std::fs::File::open(DIR)?.sync_all(): open the directory, fsync it, close it.
static std::expected<void, int> sync_dir(std::string_view dir) {
    auto fd = sys::open_trusted(dir, O_RDONLY | O_DIRECTORY, 0);
    if (!fd) {
        return std::unexpected(errno_of(fd.error()));
    }
    auto r = sys::fsync(fd->as_raw_fd());
    return r ? std::expected<void, int>{} : std::unexpected(errno_of(r.error()));
}

/// std::fs::read_dir(PATH)?.flatten() over file names (std::fs::DirEntry::file_name is the raw
/// bytes; the type byte is fs::DirEntry::file_type().is_dir()).
static std::expected<std::vector<std::pair<std::string, bool>>, int> read_dir_names(
    std::string_view path) {
    auto fd = sys::open_trusted(path, O_RDONLY | O_DIRECTORY, 0);
    if (!fd) {
        return std::unexpected(errno_of(fd.error()));
    }
    auto d = sys::DirStream::from_fd(std::move(*fd));
    if (!d) {
        return std::unexpected(errno_of(d.error()));
    }
    std::vector<std::pair<std::string, bool>> out;
    while (const auto e = d->next_entry()) {
        out.emplace_back(e->name, e->dtype == DT_DIR);
    }
    return out;
}

/// std::fs::symlink: symlinkat(target, AT_FDCWD, linkpath).
static std::expected<void, int> symlink_file(std::string_view target, std::string_view linkpath) {
    auto r = sys::symlinkat(target, AT_FDCWD, linkpath);
    return r ? std::expected<void, int>{} : std::unexpected(errno_of(r.error()));
}

/// std::path::Path::exists(): a stat that succeeds (symlink_metadata: no link followed).
static bool path_exists(std::string_view path) {
    return static_cast<bool>(sys::fstatat(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW));
}

// C++: KeepKind, KeepPlan, Staged, TrashClass, TrashEntry, TrashEntries, TrashHolding and
// ProtectState are declared by overlay.hpp (ovcore), in Rust order; the functions below are mine.

/// The classifier half's functions this file calls (src/overlay/trash_git.cpp).
std::optional<uint64_t> stamp_seq(std::string_view stamp);
TrashEntries trash_load(std::string_view trash);

/// Copy the regular file SRC to the new file DST (same mode), checking that
/// SRC is still the file planned (IDENT: dev, ino) and regular. Opened with
/// O_NONBLOCK and O_NOFOLLOW: nothing here can wait for another process.
/// SYNC: the copy's data reaches the disk before this returns.
std::expected<uint64_t, FsError> trash_copy_regular(
    std::string_view src, std::string_view dst,
    const std::tuple<uint64_t, uint64_t, uint64_t, int64_t, int64_t> &ident, bool sync) {
    // C++: Rust std::fs::OpenOptions::open has an absolute path and a custom flag (no
    // O_DIRECTORY); openat2's resolve_clamp_permission (kernel 6.x) refuses OPENAT2_RESOLVE_IN_ROOT
    // for such an open, so this is plain open(2) with the same flags, which also keeps the FIFO
    // unopened (O_NONBLOCK: open succeeds or fails, it never waits for a writer).
    sys::UniqueFd from(::open(std::string(src).c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (!from) {
        return std::unexpected(FsError::from_errno(errno));
    }
    auto m = sys::fstat(from.as_raw_fd());
    if (!m) {
        return std::unexpected(m.error());
    }
    const bool regular = S_ISREG(m->st_mode);
    if (!regular ||
        std::make_pair(static_cast<std::uint64_t>(m->st_dev),
                       static_cast<std::uint64_t>(m->st_ino)) !=
            std::make_pair(std::get<0>(ident), std::get<1>(ident))) {
        // C++: dev/ino are always Some (raw_os_error() is None only for the ErrorKind variants
        // Rust creates itself, which never reach here): the caller cannot tell the two cases
        // apart, and nothing observable differs, both give Err(EAGAIN).
        return std::unexpected(FsError::from_errno(EAGAIN));
    }
    auto to = sys::open_trusted(dst, O_WRONLY | O_CREAT | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC,
                                static_cast<mode_t>(m->st_mode & 07777));
    if (!to) {
        return std::unexpected(to.error());
    }
    // std::io::copy: the read, then the write, per 8 KiB chunk.
    std::uint64_t n = 0;
    std::vector<std::uint8_t> buf(8 * 1024);
    for (;;) {
        auto r = sys::read(from.as_raw_fd(), buf.data(), buf.size());
        if (!r) {
            return std::unexpected(r.error());
        }
        if (*r == 0) {
            break;
        }
        std::size_t done = 0;
        while (done < *r) {
            auto w = sys::write(to->as_raw_fd(), buf.data() + done, *r - done);
            if (!w) {
                return std::unexpected(w.error());
            }
            done += *w;
        }
        n += *r;
    }
    if (sync) {
        if (auto s = sys::fsync(to->as_raw_fd()); !s) {
            return std::unexpected(s.error());
        }
    }
    return n;
}

/// Rust `{:?}` of `std::time::Duration::from_secs_f64(S)`: "0ns", "500ms", "3s", "10s", "1ns"
/// (measured with rustc 2026-12-11, logs/dur.rs; config.rs admits 0.0..=3600.0, and a finite f64
/// that from_secs_f64 accepts rounds to whole nanoseconds).
static std::string rust_duration_debug(double secs) {
    const auto ns = static_cast<uint64_t>(secs * 1e9);
    if (ns % 1'000'000'000 == 0) {
        return std::format("{}s", ns / 1'000'000'000);
    }
    if (ns % 1'000'000 == 0) {
        return std::format("{}ms", ns / 1'000'000);
    }
    if (ns % 1'000 == 0) {
        return std::format("{}µs", ns / 1'000);
    }
    return std::format("{}ns", ns);
}

/// std::path::Path::parent for the absolute paths here (<trash>/<stamp>/<rel>): nullopt for "/".
static std::optional<std::string> path_parent(const std::string& p) {
    const std::size_t slash = p.rfind('/');
    if (slash == std::string::npos || slash == 0) {
        return std::nullopt;
    }
    if (slash == p.size() - 1) {
        return path_parent(p.substr(0, slash));
    }
    return p.substr(0, slash);
}

/// fsync the directories from DST's parent up to TRASH (the entry's new
/// names), so an unclean reset after the original's removal finds the kept
/// file.
std::expected<void, FsError> trash_sync_dirs(std::string_view trash, std::string_view dst) {
    std::optional<std::string> d = path_parent(std::string(dst));
    while (d.has_value()) {
        auto r = sync_dir(*d);
        if (!r) {
            return std::unexpected(FsError::from_errno(r.error()));
        }
        if (*d == trash) {
            break;
        }
        d = path_parent(*d);
    }
    return {};
}

/// Record an eviction (an entry removed to make room) in <trash>.log.
void trash_log_eviction(std::string_view trash, std::string_view stamp, uint64_t bytes) {
    (void)append_file(
        std::string(trash) + ".log",
        std::format("{{\"evicted\": \"{}\", \"bytes\": {}, \"class\": \"in-git\"}}\n", stamp,
                    bytes));
    LOG_WARN("trash: evicted {} ({} bytes, its content is in git) to stay within trash_max", stamp,
             bytes);
}

/// Record a removal refused because its file does not fit in the trash.
void trash_log_refused(std::string_view trash, std::string_view rel, uint64_t bytes, uint64_t max,
                       const TrashHolding& kept) {
    (void)append_file(
        std::string(trash) + ".log",
        std::format(
            "{{\"refused\": {}, \"bytes\": {}, \"trash_max\": {}, \"short_by\": {}, "
            "\"precious\": [{}, {}], \"unclassified\": [{}, {}], \"in_git\": [{}, {}]}}\n",
            dbg(rel), bytes, max, kept.short_by(bytes, max), kept.precious.first,
            kept.precious.second, kept.unclassified.first, kept.unclassified.second,
            kept.in_git.first, kept.in_git.second));
}

/// Whether NEED more bytes fit in MAX once every evictable (in-git) entry is
/// gone, i.e. whether evicting could ever make room for them. Precious and
/// unclassified entries are never evicted, so they count as fixed. The
/// oversize exception (one entry larger than MAX kept into an otherwise empty
/// trash) is the caller's: it holds only when nothing else would remain.
bool trash_fits_after_eviction(const TrashEntries& entries, uint64_t need, uint64_t max) {
    std::uint64_t fixed = 0;
    std::uint64_t fixed_count = 0;
    for (const auto& [stamp, e] : entries) {
        (void)stamp;
        if (e.class_ != TrashClass::InGit) {
            fixed += e.bytes;
            fixed_count += 1;
        }
    }
    return fixed + need <= max || fixed_count == 0;
}

uint64_t trash_bytes(const TrashEntries& entries) {
    std::uint64_t sum = 0;
    for (const auto& [stamp, e] : entries) {
        (void)stamp;
        sum += e.bytes;
    }
    return sum;
}

/// Stamps by sequence (the version order), then by name.
std::strong_ordering stamp_order(std::string_view a, std::string_view b) {
    // C++: Rust Option<u64>::cmp, then str::cmp; std::optional and string_view have that order.
    if (const std::strong_ordering o = stamp_seq(a) <=> stamp_seq(b); o != 0) {
        return o;
    }
    return a <=> b;
}

/// Evict in-git entries, oldest first, until NEED more bytes fit in MAX or
/// none is left. Precious and unclassified entries are never evicted. Callers
/// must have checked trash_fits_after_eviction first: evicting when the
/// removal is going to be refused anyway would lose recoverable deleted files
/// for nothing.
void trash_make_room(std::string_view trash, TrashEntries& entries, uint64_t need, uint64_t max) {
    while (trash_bytes(entries) + need > max) {
        std::optional<std::string> oldest;
        for (const auto& [k, e] : entries) {
            if (e.class_ == TrashClass::InGit &&
                (!oldest.has_value() || stamp_order(k, *oldest) == std::strong_ordering::less)) {
                oldest = k;
            }
        }
        if (!oldest.has_value()) {
            return;
        }
        auto it = entries.find(*oldest);
        if (it == entries.end()) {
            return;
        }
        const TrashEntry e = std::move(it->second);
        entries.erase(it);
        auto r = remove_tree(std::string(trash) + "/" + *oldest);
        if (r) {
            trash_log_eviction(trash, *oldest, e.bytes);
        } else if (r.error() == ENOENT) {
            // Err(err) if err.kind() == ErrorKind::NotFound => {}
        } else {
            LOG_WARN("trash: evicting {} failed ({}); it is no longer counted", *oldest,
                     io_error_display(r.error()));
        }
    }
}

/// Rust str::lines: split at '\n', a trailing '\r' of each line removed; a final '\n' yields no
/// empty last line ("" yields no line).
static std::vector<std::string> rust_lines(const std::string& text) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t nl = text.find('\n', i);
        const std::size_t end = nl == std::string::npos ? text.size() : nl;
        std::string line = text.substr(i, end - i);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        out.push_back(std::move(line));
        if (nl == std::string::npos) {
            break;
        }
        i = nl + 1;
    }
    return out;
}

static bool trim_start_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\x0b' || c == '\x0c';
}

/// The VALUE of `"KEY":` in LINE as Rust's closure `field` of trash_consume_expired finds it:
/// the text after the key, leading blanks removed, then every leading '"' removed, up to the next
/// '"', ',' or '}'.
static std::optional<std::string_view> expiry_field(std::string_view line, std::string_view key) {
    const std::size_t at = line.find(std::format("\"{}\":", key));
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    std::size_t i = at + key.size() + 3;
    while (i < line.size() && trim_start_space(line[i])) {
        ++i;
    }
    while (i < line.size() && line[i] == '"') {
        ++i;
    }
    std::size_t j = i;
    while (j < line.size() && line[j] != '"' && line[j] != ',' && line[j] != '}') {
        ++j;
    }
    return line.substr(i, j - i);
}

/// Rust `s.trim().parse::<u64>().ok()`, the numeric part: blanks trimmed at both ends, then ASCII
/// digits only, no sign, no overflow.
static std::optional<std::uint64_t> parse_u64_trimmed(std::string_view s) {
    while (!s.empty() && trim_start_space(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && trim_start_space(s.back())) {
        s.remove_suffix(1);
    }
    if (s.empty()) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const std::uint64_t d = static_cast<std::uint64_t>(c - '0');
        if (v > (std::numeric_limits<std::uint64_t>::max() - d) / 10) {
            return std::nullopt;
        }
        v = v * 10 + d;
    }
    return v;
}

/// Consume the reports of the client's expiry: <trash>.expired.d/<name>,
/// each file one `{"expired": "<stamp>", "bytes": N}` (N: the bytes it
/// removed), written whole and renamed into place, so no report is lost
/// or read half-written; names starting with '.' are still being written.
/// A file is removed after it is read. The reported bytes leave the
/// accounting; an entry whose bytes are all reported (or whose directory
/// is gone) leaves it entirely.
void trash_consume_expired(std::string_view trash, TrashEntries& entries) {
    const std::string dir = std::string(trash) + ".expired.d";
    auto rd = read_dir_names(dir);
    if (!rd) {
        return;
    }
    for (const auto& [name, is_dir] : *rd) {
        (void)is_dir;
        // Rust: f.file_name().to_string_lossy().starts_with('.').
        if (!name.empty() && name[0] == '.') {
            continue;
        }
        const std::string path = dir + "/" + name;
        std::string text;
        // C++: Rust read_to_string: an invalid UTF-8 file gives Err(InvalidData), which
        // unwrap_or_default turns into "" (same as no text). Expiry reports are ASCII.
        if (auto t = read_file(path); t) {
            text = std::move(*t);
        }
        (void)sys::unlinkat(AT_FDCWD, path, 0);
        for (const std::string& line : rust_lines(text)) {
            const std::optional<std::string_view> stamp = expiry_field(line, "expired");
            const std::optional<std::string_view> bytes_text = expiry_field(line, "bytes");
            std::optional<std::uint64_t> bytes;
            if (bytes_text.has_value()) {
                bytes = parse_u64_trimmed(*bytes_text);
            }
            if (!stamp.has_value() || !bytes.has_value()) {
                LOG_WARN("trash: ignoring a malformed expiry report {}: {}", path, line);
                continue;
            }
            const bool gone = !path_exists(std::string(trash) + "/" + std::string(*stamp));
            auto it = entries.find(std::string(*stamp));
            if (it != entries.end()) {
                it->second.bytes = it->second.bytes > *bytes ? it->second.bytes - *bytes : 0;
                if (it->second.bytes == 0 || gone) {
                    entries.erase(it);
                }
            }
        }
    }
}

/// Rust split(|b| *b == b'/').filter(|c| !c.is_empty()).
static std::vector<std::string_view> slash_components(std::string_view p) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i <= p.size()) {
        std::size_t j = p.find('/', i);
        if (j == std::string_view::npos) {
            j = p.size();
        }
        if (j > i) {
            out.push_back(p.substr(i, j - i));
        }
        i = j + 1;
    }
    return out;
}

/// How PATH (relative, '/'-separated) stands to PATTERNS (each
/// '/'-separated; a component `*` matches one name, `**` one or more).
ProtectState protect_match(const std::vector<std::string>& patterns, std::string_view path) {
    const std::vector<std::string_view> comps = slash_components(path);
    ProtectState best = ProtectState::Free;
    for (const std::string& p : patterns) {
        const std::vector<std::string_view> pat = slash_components(p);
        switch (protect_walk(pat, comps)) {
        case ProtectState::Protected:
            return ProtectState::Protected;
        case ProtectState::OnWay:
            best = ProtectState::OnWay;
            break;
        case ProtectState::Free:
            break;
        }
    }
    return best;
}

ProtectState protect_walk(const std::vector<std::string_view>& pat,
                          const std::vector<std::string_view>& path) {
    if (pat.empty()) {
        return ProtectState::Protected; // the pattern matched a prefix of PATH
    }
    if (path.empty()) {
        return ProtectState::OnWay;
    }
    if (pat[0] == "**") {
        const ProtectState a =
            protect_walk(std::vector<std::string_view>(pat.begin() + 1, pat.end()),
                         std::vector<std::string_view>(path.begin() + 1, path.end()));
        if (a == ProtectState::Protected) {
            return a;
        }
        const ProtectState b =
            protect_walk(pat, std::vector<std::string_view>(path.begin() + 1, path.end()));
        if (b == ProtectState::Protected || a == ProtectState::OnWay) {
            return b == ProtectState::Protected ? b : ProtectState::OnWay;
        }
        return b;
    }
    if (pat[0] == "*" || pat[0] == path[0]) {
        return protect_walk(std::vector<std::string_view>(pat.begin() + 1, pat.end()),
                            std::vector<std::string_view>(path.begin() + 1, path.end()));
    }
    return ProtectState::Free;
}

// ---------------------------------------------------------------------------------------------
// OverlayFs methods (overlay.rs 519-1027). C++: in namespace ovl until ovcore's overlay.hpp lands;
// they then move into the OverlayFs class without other changes (the pre-stage, below).
// trash_wake, upper_file and upper_size are ovcore's (src/overlay/core.cpp) and not defined here.
// ---------------------------------------------------------------------------------------------

/// What keeping the upper-layer file behind NODE_ID takes (an lstat;
/// no data is read): Ok(None) when there is nothing to keep. COPY: the
/// file is about to be truncated in place, so its content is copied.
/// The caller holds the inode lock and decided with upper_file.
std::expected<std::optional<KeepPlan>, int>
OverlayFs::trash_plan(const OverlayInner &inner, NodeId node_id, bool copy) const {
    if (!config.trash.has_value() || !config.upperdir.has_value()) {
        return std::optional<KeepPlan>{};
    }
    if (inner.nodes.get(node_id) == nullptr) {
        return std::optional<KeepPlan>{};
    }
    const std::string path = inner.node_path(node_id);
    std::string rel(trim_rel(path));
    if (rel.empty() || rel == ".") {
        return std::optional<KeepPlan>{};
    }
    // trash_exclude: nothing is kept, so nothing is classified or
    // refused for the trash bound (every caller stages only a plan).
    for (const std::string &p : config.trash_exclude) {
        if (rel.starts_with(p) && (rel.size() == p.size() || rel[p.size()] == '/')) {
            return std::optional<KeepPlan>{};
        }
    }
    const std::string src = *config.upperdir + "/" + rel;
    auto meta = sys::fstatat(AT_FDCWD, src, AT_SYMLINK_NOFOLLOW);
    if (!meta) {
        LOG_WARN("trash: lstat of {} failed ({}); the operation is refused", src,
                 io_error_display(meta.error().err));
        return std::unexpected(meta.error().err);
    }
    const bool is_file = S_ISREG(meta->st_mode);
    const bool is_symlink = S_ISLNK(meta->st_mode);
    // A file with one link is kept by a hard link (no copy, same bytes).
    // A regular file with more links is copied: another name could still
    // change or empty the kept version. A symlink with more links is
    // recreated (readlink + symlink), never copied through: its target
    // may be anything. Other files with more links (FIFO, socket,
    // device) hold no data: a hard link keeps them exactly, and nothing
    // is ever opened (opening a FIFO blocks until a writer comes).
    KeepKind kind;
    if (copy) {
        if (!is_file) {
            return std::optional<KeepPlan>{};
        }
        kind = KeepKind::Copy;
    } else if (meta->st_nlink > 1 && is_file) {
        kind = KeepKind::Copy;
    } else if (meta->st_nlink > 1 && is_symlink) {
        kind = KeepKind::Symlink;
    } else {
        kind = KeepKind::Link;
    }
    return std::optional<KeepPlan>{KeepPlan{
        .src = src,
        .rel = rel,
        .kind = kind,
        .size = static_cast<std::uint64_t>(meta->st_size),
        .ident = std::tuple<uint64_t, uint64_t, uint64_t, int64_t, int64_t>{
            static_cast<std::uint64_t>(meta->st_dev),
            static_cast<std::uint64_t>(meta->st_ino),
            static_cast<std::uint64_t>(meta->st_size),
            static_cast<std::int64_t>(meta->st_mtim.tv_sec),
            static_cast<std::int64_t>(meta->st_mtim.tv_nsec)},
    }};
}

/// Make the trash entry PLAN describes, as <trash>/<ns>-<seq>/<rel>.
/// Called with no inode lock held when PLAN copies data (Copy), under
/// it otherwise (a link or a symlink: metadata only).
///
/// No removal ever succeeds without its file in the trash. With
/// trash_max, room is made by evicting entries whose content is in git
/// (oldest first); precious entries (content not in git) and entries not
/// classified yet are never evicted. One entry larger than trash_max is
/// kept whole when nothing else would remain in the trash. Anything else
/// that does not fit is refused with ENOSPC, the log saying what is full
/// and by how much. The entry is counted here, before its file is made,
/// so concurrent removals cannot all pass the same check. A failure
/// keeps nothing, removes nothing else from the trash, and is returned
/// for the caller to refuse its operation with. With fsync (the
/// default) the kept file and the directories leading to it are synced
/// before the caller removes or truncates the original.
std::expected<Staged, int> OverlayFs::trash_stage(KeepPlan plan, bool may_wait) {
    if (may_wait) {
        this->trash_wait_fit(plan.size);
    }
    if (!config.trash.has_value()) {
        return Staged{.plan = std::move(plan), .stamp = std::nullopt};
    }
    const std::string &trash = *config.trash;
    const std::string stamp = this->trash_new_stamp(trash);
    {
        auto &shared = *trash_shared;
        // Rust: guard.get_or_insert_with(|| trash_load(trash)) at every use (the first fills it).
        std::unique_lock lock(shared.entries_mutex);
        const auto get_or_load = [&shared, &trash]() -> TrashEntries & {
            if (!shared.entries.has_value()) {
                shared.entries = trash_load(trash);
            }
            return *shared.entries;
        };
        trash_consume_expired(trash, get_or_load());
        const std::uint64_t max = config.trash_max;
        if (max > 0) {
            const TrashHolding kept = TrashHolding::of(get_or_load());
            const auto fits = [max, &plan](const TrashHolding &k) {
                return k.fixed_bytes() + plan.size <= max || k.fixed_count() == 0;
            };
            // Evict only when the new entry then fits: evicting for a
            // removal that is refused anyway would lose recoverable
            // deleted files for nothing (evict-on-fit).
            if (!fits(kept) && !(trash_fits_after_eviction(get_or_load(), plan.size, max) &&
                                 kept.in_git.first > 0)) {
                std::string pending;
                if (kept.unclassified.first > 0 && kept.precious.second + plan.size <= max) {
                    // Rust: format!("... {} s ...", if may_wait { classify_wait } else { 0.0 })
                    // with {:?} of the seconds as a Duration (from_secs_f64).
                    pending =
                        std::format("; {} trash entries pending classification after waiting up "
                                    "to {} (classify_wait); retry",
                                    kept.unclassified.first,
                                    rust_duration_debug(may_wait ? config.classify_wait : 0.0));
                }
                LOG_WARN(
                    "trash: full: keeping {} ({} bytes) needs {} bytes more than trash_max={} "
                    "allows; the trash holds {} precious entries ({} bytes, content not in git) "
                    "and {} not yet classified ({} bytes), which are never evicted, and {} whose "
                    "content is in git ({} bytes); the removal is refused (ENOSPC){}",
                    from_utf8_lossy(plan.rel), plan.size, kept.short_by(plan.size, max), max,
                    kept.precious.first, kept.precious.second, kept.unclassified.first,
                    kept.unclassified.second, kept.in_git.first, kept.in_git.second, pending);
                trash_log_refused(trash, plan.rel, plan.size, max, kept);
                lock.unlock();
                // Content may have been committed since: check again.
                this->trash_wake(true);
                return std::unexpected(ENOSPC);
            }
            trash_make_room(trash, get_or_load(), plan.size, max);
        }
        get_or_load()[stamp] = TrashEntry{
            .bytes = plan.size,
            .rel = plan.rel,
            .class_ = std::nullopt,
        };
    }
    const std::string dir = trash + "/" + stamp;
    const std::string dst = dir + "/" + plan.rel;
    const bool sync = config.fsync;
    // Rust: let made = (|| -> std::io::Result<()> { ... })(): the first failure.
    std::optional<int> made_err;
    {
        const auto made = [&]() -> std::expected<void, int> {
            // Rust: if let Some(parent) = dst.parent(): always Some here (<trash>/<stamp>/<rel>).
            if (auto r = create_dir_all(*path_parent(dst)); !r) {
                return std::unexpected(r.error());
            }
            switch (plan.kind) {
            case KeepKind::Link:
                if (auto r = sys::linkat(AT_FDCWD, plan.src, AT_FDCWD, dst, 0); !r) {
                    return std::unexpected(errno_of(r.error()));
                }
                break;
            case KeepKind::Symlink: {
                auto target = sys::readlinkat(AT_FDCWD, plan.src);
                if (!target) {
                    return std::unexpected(errno_of(target.error()));
                }
                if (auto r = symlink_file(*target, dst); !r) {
                    return std::unexpected(r.error());
                }
                break;
            }
            case KeepKind::Copy:
                if (auto r = trash_copy_regular(plan.src, dst, plan.ident, sync); !r) {
                    return std::unexpected(errno_of(r.error()));
                }
                break;
            }
            if (sync) {
                if (auto r = trash_sync_dirs(trash, dst); !r) {
                    return std::unexpected(errno_of(r.error()));
                }
            }
            return {};
        };
        const auto r = made();
        if (!r) {
            made_err = r.error();
        }
    }
    if (!made_err.has_value()) {
        // Classified in the background (removal and truncation alike).
        this->trash_wake(false);
        return Staged{.plan = std::move(plan), .stamp = stamp};
    }
    // Err(e)
    const int e = *made_err;
    (void)remove_tree(dir);
    {
        auto &shared = *trash_shared;
        std::unique_lock lock(shared.entries_mutex);
        if (shared.entries.has_value()) {
            shared.entries->erase(stamp);
        }
    }
    LOG_WARN(
        "trash: keeping {} failed ({}); the operation is refused and the trash is left as it was",
        from_utf8_lossy(plan.rel), io_error_display(e));
    return std::unexpected(e);
}

/// Before a removal or truncation that keeps SIZE bytes, with no inode
/// lock held: when the entry fits only once entries not yet classified
/// turn out to be in git, wait for the classifying thread (it runs git;
/// this request never does) for at most classify_wait= seconds (default
/// 10: a burst of removals of large committed files needed more than 3
/// s once). Only a removal that would otherwise be refused waits. The
/// classifier never goes through the mount (it reads the layers), so the
/// directory lock the kernel holds for this request cannot stall it.
void OverlayFs::trash_wait_fit(uint64_t size) {
    if (!config.trash.has_value() || config.trash_max == 0) {
        return;
    }
    const std::string &trash = *config.trash;
    const std::uint64_t max = config.trash_max;
    // Rust Duration::from_secs_f64 (config.rs admits 0.0..=3600.0 only).
    const std::uint64_t wait_ns = static_cast<std::uint64_t>(config.classify_wait * 1e9);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(wait_ns);
    for (;;) {
        {
            auto &shared = *trash_shared;
            std::unique_lock lock(shared.entries_mutex);
            const auto get_or_load = [&shared, &trash]() -> TrashEntries & {
                if (!shared.entries.has_value()) {
                    shared.entries = trash_load(trash);
                }
                return *shared.entries;
            };
            get_or_load();
            // Evict-on-fit here too: the wait loop only ever evicts when
            // the waiting removal then fits, so a removal that ends up
            // refused leaves every trash entry intact.
            const TrashHolding k0 = TrashHolding::of(get_or_load());
            const bool fits0 = k0.fixed_bytes() + size <= max || k0.fixed_count() == 0;
            if (!fits0 && k0.in_git.first > 0 &&
                trash_fits_after_eviction(get_or_load(), size, max)) {
                trash_make_room(trash, get_or_load(), size, max);
            }
            const TrashHolding k = TrashHolding::of(get_or_load());
            const bool fits = k.fixed_bytes() + size <= max || k.fixed_count() == 0;
            if (fits || k.unclassified.first == 0 || k.precious.second + size > max) {
                return;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return;
        }
        auto &shared = *trash_shared;
        std::unique_lock rounds_lock(shared.rounds_mutex);
        const std::uint64_t seen = shared.rounds;
        // No inode lock is held here (the entries lock was released above).
        this->trash_wake(false);
        while (shared.rounds == seen && std::chrono::steady_clock::now() < deadline) {
            shared.round_done.wait_until(rounds_lock, deadline);
        }
    }
}

/// A staged entry whose operation did not happen: removed again.
void OverlayFs::trash_discard(Staged staged) {
    if (config.trash.has_value() && staged.stamp.has_value()) {
        const std::string &trash = *config.trash;
        (void)remove_tree(trash + "/" + *staged.stamp);
        auto &shared = *trash_shared;
        std::unique_lock lock(shared.entries_mutex);
        if (shared.entries.has_value()) {
            shared.entries->erase(*staged.stamp);
        }
    }
}

/// The next stamp <ns>-<seq>. The sequence orders the versions
/// (undelete --version): it continues after the highest one kept, so a
/// wall clock stepping backwards (the ns part) cannot reorder them,
/// across remounts too.
std::string OverlayFs::trash_new_stamp(std::string_view trash) {
    {
        auto &shared = *trash_shared;
        std::unique_lock lock(shared.entries_mutex);
        if (!shared.entries.has_value()) {
            shared.entries = trash_load(trash);
        }
    }
    // Rust: SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_nanos()).unwrap_or(0).
    const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count();
    const std::uint64_t unix_nanos = ns < 0 ? 0 : static_cast<std::uint64_t>(ns);
    const std::uint64_t seq = TRASH_SEQ.fetch_add(1, std::memory_order_relaxed);
    return std::format("{:020}-{}", unix_nanos, seq);
}

/// Keep the upper-layer file behind (PARENT, NAME) before an unlink or a
/// rename over it, in two steps, so that no data is copied while the
/// inode lock is held: (1) here, with no lock held, a file that must be
/// copied is copied (its identity recorded); (2) trash_keep_locked, under
/// the write lock of the operation, checks the identity and keeps
/// anything else (a link) itself. Ok(None): nothing to copy.
std::expected<std::optional<Staged>, int> OverlayFs::trash_prestage(uint64_t parent,
                                                                   std::string_view name) {
    if (!config.trash.has_value()) {
        return std::optional<Staged>{};
    }
    std::optional<KeepPlan> plan;
    {
        auto inner = this->inner.write();
        const std::optional<NodeId> node_id = inner->do_lookup_file(parent, std::string_view(name), config);
        if (!node_id.has_value()) {
            return std::optional<Staged>{};
        }
        if (inner->is_whiteout_or_missing(*node_id) || !this->upper_file(*inner, *node_id)) {
            return std::optional<Staged>{};
        }
        auto p = this->trash_plan(*inner, *node_id, false);
        if (!p) {
            return std::unexpected(p.error());
        }
        plan = std::move(*p);
    }
    // A link or a symlink is kept under the write lock (metadata only): only make sure it fits,
    // waiting here, with no lock held, if it has to.
    if (!plan.has_value()) {
        return std::optional<Staged>{};
    }
    if (plan->kind != KeepKind::Copy) {
        this->trash_wait_fit(plan->size);
        return std::optional<Staged>{};
    }
    auto staged = this->trash_stage(std::move(*plan), true);
    if (!staged) {
        return std::unexpected(staged.error());
    }
    return std::optional<Staged>{std::move(*staged)};
}

/// Step (2) of trash_prestage, under the operation's write lock: the
/// entry for NODE_ID, ready to commit once the operation succeeded.
/// Err(None): the file changed since PRE was copied (or now needs a
/// copy): the caller drops the lock and starts again.
std::expected<std::optional<Staged>, std::optional<int>>
OverlayFs::trash_keep_locked(const OverlayInner &inner, NodeId node_id,
                             std::optional<Staged> pre) {
    auto plan = this->trash_plan(inner, node_id, false);
    if (!plan) {
        if (pre.has_value()) {
            this->trash_discard(std::move(*pre));
        }
        return std::unexpected(std::optional<int>{plan.error()});
    }
    if (!plan->has_value()) {
        if (pre.has_value()) {
            this->trash_discard(std::move(*pre));
        }
        return std::optional<Staged>{};
    }
    if ((*plan)->kind == KeepKind::Copy) {
        if (pre.has_value() && pre->plan.ident == (*plan)->ident &&
            pre->plan.rel == (*plan)->rel) {
            return std::optional<Staged>{std::move(*pre)};
        }
        if (pre.has_value()) {
            this->trash_discard(std::move(*pre));
        }
        return std::unexpected(std::optional<int>{});
    }
    if (pre.has_value()) {
        this->trash_discard(std::move(*pre));
    }
    auto staged = this->trash_stage(std::move(**plan), false);
    if (!staged) {
        return std::unexpected(std::optional<int>{staged.error()});
    }
    return std::optional<Staged>{std::move(*staged)};
}

/// Before a truncation of the caller's own (upper-only) file to
/// NEW_SIZE (None: O_TRUNC): keep a copy of its content. The plan is
/// taken under the read lock; the copy is made after it is dropped.
/// The caller discards the returned entry when its truncation fails.
std::expected<std::optional<Staged>, int> OverlayFs::trash_before_truncate(
    unsigned long ino, std::optional<std::uint64_t> new_size) {
    if (!config.trash.has_value()) {
        return std::optional<Staged>{};
    }
    std::optional<KeepPlan> plan;
    {
        // Rust: let inner = self.inner->read() for the whole block.
        auto inner = this->inner.read();
        const std::optional<NodeId> nid = inner->lookup_node_id(ino);
        if (!nid.has_value()) {
            return std::optional<Staged>{};
        }
        if (!this->upper_file(*inner, *nid)) {
            return std::optional<Staged>{};
        }
        const std::uint64_t size = this->upper_size(*inner, *nid);
        if (size == 0 || (new_size.has_value() && *new_size >= size)) {
            return std::optional<Staged>{};
        }
        auto p = this->trash_plan(*inner, *nid, true);
        if (!p) {
            return std::unexpected(p.error());
        }
        plan = std::move(*p);
    }
    if (!plan.has_value()) {
        return std::optional<Staged>{};
    }
    auto staged = this->trash_stage(std::move(*plan), true);
    if (!staged) {
        return std::unexpected(staged.error());
    }
    return std::optional<Staged>{std::move(*staged)};
}

/// How the path NAME in directory PARENT (a FUSE inode) stands to the
/// protect= patterns.
// C++: Rust's `self.inner.read()` is a `&RwLock`, which needs no `self` binding; C++'s `read()` is
// a non-const member. ovcore holds `inner` in the (mutable) daemon object; `const_cast` here stands
// for the shared borrow argument Rust passes implicitly, and the call never writes.
ProtectState OverlayFs::protect_state(uint64_t parent, std::string_view name) const {
    if (config.protect.empty()) {
        return ProtectState::Free;
    }
    std::string path;
    if (parent == 1) {
        path.clear();
    } else {
        // Rust: let inner = self.inner.read() until the path is built.
        auto inner = const_cast<OverlayFs *>(this)->inner.read();
        const std::optional<NodeId> id = inner->lookup_node_id(parent);
        if (!id.has_value()) {
            // An unknown parent: treat as protected rather than guess.
            return ProtectState::Protected;
        }
        path = inner->node_path(*id);
    }
    if (!path.empty() && path != ".") {
        path.push_back('/');
    } else {
        path.clear();
    }
    path.append(name);
    return protect_match(config.protect, path);
}

/// A protected entry: the path NAME in PARENT is protected (it or one of
/// its ancestors matches a protect= pattern).
bool OverlayFs::protected_entry(uint64_t parent, std::string_view name) const {
    return this->protect_state(parent, name) == ProtectState::Protected;
}

/// Whether a new entry NAME in PARENT is refused: a protected path, or
/// (for a symlink, or a directory or symlink renamed there) a path on
/// the way to a protected one.
bool OverlayFs::protected_new(uint64_t parent, std::string_view name, bool dir_or_link) const {
    switch (this->protect_state(parent, name)) {
    case ProtectState::Protected:
        return true;
    case ProtectState::OnWay:
        return dir_or_link;
    case ProtectState::Free:
        return false;
    }
    return false;
}

/// Whether the entry NAME in PARENT is a directory or a symlink (an
/// entry that cannot be found counts as one: refuse rather than guess).
bool OverlayFs::dir_or_link_entry(unsigned long parent, std::string_view name) {
    auto inner = this->inner.write();
    const std::optional<NodeId> id = inner->do_lookup_file(parent, std::string_view(name), config);
    if (!id.has_value()) {
        return true;
    }
    const OvlNode *n = inner->nodes.get(*id);
    if (n == nullptr) {
        return true;
    }
    if (n->is_dir()) {
        return true;
    }
    switch (n->mode & S_IFMT) {
    case S_IFLNK:
        return true;
    case 0: {
        const auto m = this->upper_meta(*inner, *id);
        if (m.has_value()) {
            return S_ISLNK(m->st_mode) || S_ISDIR(m->st_mode);
        }
        const std::size_t layer = n->layer_idx;
        const std::string path = inner->node_path(*id);
        const OvlLayer *l = layer < inner->layers.size() ? &inner->layers[layer] : nullptr;
        if (l == nullptr) {
            return true;
        }
        auto st = l->ds->statat(trim_rel(path), AT_SYMLINK_NOFOLLOW, STATX_TYPE);
        if (!st.has_value()) {
            return true;
        }
        const mode_t t = st->st_mode & S_IFMT;
        return t == S_IFLNK || t == S_IFDIR;
    }
    default:
        return false;
    }
}

/// Whether inode INO is a protected entry, by identity (the overlay
/// inode of a protected name directly below the root), so a hard link
/// to it cannot be used to change it.
bool OverlayFs::protected_inode(unsigned long ino) {
    if (config.protect.empty()) {
        return false;
    }
    auto inner = this->inner.write();
    const std::optional<NodeId> node_id = inner->lookup_node_id(ino);
    if (!node_id.has_value()) {
        return false;
    }
    // By path: the node or one of its ancestors matches a pattern.
    const std::string path = inner->node_path(*node_id);
    if (path != "." && protect_match(config.protect, path) == ProtectState::Protected) {
        return true;
    }
    const OvlNode *n = inner->nodes.get(*node_id);
    if (n == nullptr) {
        return false;
    }
    const std::tuple<std::uint64_t, std::uint64_t, std::size_t> target{n->tmp_ino, n->tmp_dev,
                                                                      n->layer_idx};
    // By the file underneath (inode and device on its layer), so a hard
    // link to a protected entry, made through the mount or beside it in
    // the upper layer, is the protected entry too.
    for (const std::string &name : config.protect) {
        if (name.find('/') != std::string::npos || name == "*" || name == "**") {
            continue;
        }
        const std::optional<NodeId> pid = inner->do_lookup_file(1, std::string_view(name), config);
        if (!pid.has_value()) {
            continue;
        }
        const OvlNode *p = inner->nodes.get(*pid);
        if (p != nullptr && !p->hidden &&
            std::tuple<std::uint64_t, std::uint64_t, std::size_t>{
                p->tmp_ino, p->tmp_dev, p->layer_idx} == target) {
            return true;
        }
    }
    return false;
}

} // namespace ovl
