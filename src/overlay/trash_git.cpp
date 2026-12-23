// SPDX-License-Identifier: GPL-2.0-or-later
//
// Translation of src/overlay.rs 5960-6661: the git side of the trash classifier --
// the protect= matcher, the git directory resolution, the classifying thread and the
// git runs it makes.

#include "overlay.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "log.hpp"
#include "sys/fs.hpp"
#include "sys/process.hpp"
#include "sys/stdfs.hpp"
#include "sys/xattr.hpp"  // ovl::sys::lsetxattr, lgetxattr (flat ovl::sys, like the other sys wrappers)
#include "util.hpp"

namespace ovl {

namespace {

// C++: Path / PathBuf / OsString are std::string (PLAN 2: paths are raw bytes end to
// end). The few Path methods this file needs are spelled out here, with Rust's
// semantics: Path::components, PathBuf::join, PathBuf::pop, Path::starts_with and
// Path::strip_prefix.

/// One component of a path as Path::components() yields it: "/" for the root, "."
/// only as the first component, ".." kept (Rust resolves neither).
std::vector<std::string> path_components(std::string_view path) {
    std::vector<std::string> out;
    std::size_t i = 0;
    if (!path.empty() && path[0] == '/') {
        out.emplace_back("/");
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
    } else if (path.size() == 1 && path[0] == '.') {
        out.emplace_back(".");
        return out;
    } else if (path.size() >= 2 && path[0] == '.' && path[1] == '/') {
        out.emplace_back(".");
        ++i;
    }
    while (i < path.size()) {
        std::size_t j = path.find('/', i);
        if (j == std::string_view::npos) {
            j = path.size();
        }
        if (j > i) {
            std::string_view c = path.substr(i, j - i);
            // Rust normalizes "." away except at the beginning of the path.
            if (!(c == "." && !out.empty())) {
                out.emplace_back(c);
            }
        }
        i = j;
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
    }
    return out;
}

/// The path the components spell: "/" for the root.
std::string path_from_components(const std::vector<std::string> &comps) {
    std::string out;
    for (const std::string &c : comps) {
        if (c == "/") {
            out = "/";
        } else if (out.empty()) {
            out = c;
        } else if (out == "/") {
            out += c;
        } else {
            out += '/';
            out += c;
        }
    }
    return out;
}

/// PathBuf::join: an absolute C replaces the base, otherwise one separator is added.
std::string path_join(std::string_view base, std::string_view c) {
    if (!c.empty() && c[0] == '/') {
        return std::string(c);
    }
    if (base.empty()) {
        return std::string(c);
    }
    std::string out(base);
    if (out.back() != '/') {
        out.push_back('/');
    }
    out.append(c);
    return out;
}

/// PathBuf::pop: drops the last component; the root and an empty path stay.
void path_pop(std::string &path) {
    std::vector<std::string> comps = path_components(path);
    if (comps.empty()) {
        return;
    }
    comps.pop_back();
    path = path_from_components(comps);
}

/// Path::strip_prefix: the components of PATH below BASE, or nullopt when PATH is not
/// below BASE.
std::optional<std::string> path_strip_prefix(std::string_view path, std::string_view base) {
    std::vector<std::string> pc = path_components(path);
    std::vector<std::string> bc = path_components(base);
    if (bc.size() > pc.size() || !std::equal(bc.begin(), bc.end(), pc.begin())) {
        return std::nullopt;
    }
    return path_from_components(std::vector<std::string>(pc.begin() + static_cast<std::ptrdiff_t>(bc.size()), pc.end()));
}

/// Path::is_absolute.
bool path_is_absolute(std::string_view path) { return !path.empty() && path[0] == '/'; }

/// [u8]::trim_ascii: u8::is_ascii_whitespace at both ends.
std::string_view trim_ascii(std::string_view s) {
    const auto is_ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\x0c' || c == '\r';
    };
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && is_ws(s[b])) {
        ++b;
    }
    while (e > b && is_ws(s[e - 1])) {
        --e;
    }
    return s.substr(b, e - b);
}

/// str::trim. C++: trims the ASCII whitespace of Rust's `char::is_whitespace`; the
/// git diagnostics this trims carry no non-ASCII whitespace.
std::string trim_rust_str(std::string_view s) {
    const auto is_ws = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\x0b' || c == '\x0c' || c == '\r';
    };
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && is_ws(s[b])) {
        ++b;
    }
    while (e > b && is_ws(s[e - 1])) {
        --e;
    }
    return std::string(s.substr(b, e - b));
}

/// Rust: `{:?}` on a Duration, for the one log line that prints GIT_LIMIT.
std::string duration_debug(std::chrono::nanoseconds d) {
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(d).count();
    const auto nanos = (d - std::chrono::seconds(secs)).count();
    if (secs > 0) {
        if (nanos == 0) {
            return std::format("{}s", secs);
        }
        return std::format("{}.{:09}s", secs, nanos);
    }
    return std::format("{}ns", nanos);
}

/// Rust: `s.split(b' ')`, every field kept including the empty ones: the header of a
/// `git ls-tree` record is "<mode> <type> <oid>".
std::vector<std::string_view> split_spaces(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    for (;;) {
        const std::size_t j = s.find(' ', i);
        if (j == std::string_view::npos) {
            out.push_back(s.substr(i));
            break;
        }
        out.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

/// The pieces of PATH split on '/', empty ones dropped: the components protect_match
/// walks.
std::vector<std::string_view> split_components(std::string_view path) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < path.size()) {
        std::size_t j = path.find('/', i);
        if (j == std::string_view::npos) {
            j = path.size();
        }
        if (j > i) {
            out.push_back(path.substr(i, j - i));
        }
        i = j + 1;
    }
    return out;
}

/// Err(Some(-1)) of git_run.
std::unexpected<std::optional<int>> git_failed() {
    return std::unexpected<std::optional<int>>(std::optional<int>(-1));
}

}  // namespace

// ---------------------------------------------------------------------------
// GIT_LIMIT, CLASSIFY_RETRY: constants, declared in overlay.hpp.
// ---------------------------------------------------------------------------

TrashShared::TrashShared(std::optional<std::string> trash, std::optional<std::string> mountpoint,
                         std::vector<std::string> git_refs, std::vector<std::string> layers,
                         std::optional<std::string> git_dir)
    : trash(std::move(trash)), mountpoint(std::move(mountpoint)), git_refs(std::move(git_refs)),
      layers(std::move(layers)), git_dir(std::move(git_dir)) {}

/// Wake the classifier (RECHECK: also check precious entries again,
/// after a refusal: content may have been committed since).
void TrashShared::notify(bool recheck) {
    std::unique_lock<std::mutex> w(wake_mutex);
    wake.first = true;
    wake.second = wake.second || recheck;
    cv.notify_one();
}

// ---------------------------------------------------------------------------
// ProtectState, protect_match, protect_walk
// ---------------------------------------------------------------------------

/// How PATH (relative, '/'-separated) stands to PATTERNS (each '/'-separated; a
/// component `*` matches one name, `**` one or more).
ProtectState protect_match(const std::vector<std::string> &patterns, std::string_view path) {
    const std::vector<std::string_view> comps = split_components(path);
    ProtectState best = ProtectState::Free;
    for (const std::string &p : patterns) {
        const std::vector<std::string_view> pat = split_components(p);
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

ProtectState protect_walk(const std::vector<std::string_view> &pat,
                          const std::vector<std::string_view> &path) {
    if (pat.empty()) {
        return ProtectState::Protected;  // the pattern matched a prefix of PATH
    }
    if (path.empty()) {
        return ProtectState::OnWay;
    }
    if (pat[0] == "**") {
        const std::vector<std::string_view> pat_rest(pat.begin() + 1, pat.end());
        const std::vector<std::string_view> path_rest(path.begin() + 1, path.end());
        const ProtectState a = protect_walk(pat_rest, path_rest);
        if (a == ProtectState::Protected) {
            return a;
        }
        const ProtectState b = protect_walk(pat, path_rest);
        if (b == ProtectState::Protected || a == ProtectState::OnWay) {
            return b == ProtectState::Protected ? b : ProtectState::OnWay;
        }
        return b;
    }
    if (pat[0] == "*" || pat[0] == path[0]) {
        const std::vector<std::string_view> pat_rest(pat.begin() + 1, pat.end());
        const std::vector<std::string_view> path_rest(path.begin() + 1, path.end());
        return protect_walk(pat_rest, path_rest);
    }
    return ProtectState::Free;
}

// ---------------------------------------------------------------------------
// GitdirState, trash_gitdir, resolves_inside
// ---------------------------------------------------------------------------

GitdirState GitdirState::none() { return GitdirState{}; }

GitdirState GitdirState::refused(std::string why) {
    GitdirState s;
    s.kind = Kind::Refused;
    s.text = std::move(why);
    return s;
}

GitdirState GitdirState::dir(std::string path) {
    GitdirState s;
    s.kind = Kind::Dir;
    s.text = std::move(path);
    return s;
}

/// The git directory named by the root `.git` of the worktree, read from the layers
/// directly (top first; a whiteout hides the layers below), never through the mount: a
/// removal waiting for the classifier holds the kernel's lock of its directory, and a
/// lookup through the mount could wait for it.
std::optional<GitdirState> trash_gitdir(const std::vector<std::string> &layers,
                                        std::string_view mountpoint) {
    bool found = false;
    std::string dotgit;
    struct ::stat meta{};
    for (const std::string &l : layers) {
        if (sys::stdfs::symlink_metadata(path_join(l, ".wh..git")).has_value()) {
            break;
        }
        const std::string path = path_join(l, ".git");
        std::expected<struct ::stat, int> m = sys::stdfs::symlink_metadata(path);
        if (m.has_value()) {
            if (S_ISCHR(m->st_mode)) {
                break;  // a whiteout
            }
            found = true;
            dotgit = path;
            meta = *m;
            break;
        }
        if (m.error() == ENOENT) {
            continue;
        }
        return std::nullopt;
    }
    if (!found) {
        return GitdirState::none();
    }
    if (!S_ISREG(meta.st_mode)) {
        return GitdirState::refused("the root .git is not a `gitdir:` file");
    }
    std::expected<std::vector<uint8_t>, int> text = sys::stdfs::read(dotgit);
    if (!text.has_value()) {
        return std::nullopt;
    }
    const std::string_view text_view(reinterpret_cast<const char *>(text->data()), text->size());
    const std::string_view trimmed = trim_ascii(text_view);
    if (!trimmed.starts_with("gitdir:")) {
        return GitdirState::refused("the root .git is not a `gitdir:` file");
    }
    const std::string_view g = trim_ascii(trimmed.substr(std::string_view("gitdir:").size()));
    const std::string gpath = path_is_absolute(g) ? std::string(g) : path_join(mountpoint, g);
    if (resolves_inside(gpath, mountpoint)) {
        return GitdirState::refused(
            std::format("the git directory {} is inside the mount", from_utf8_lossy(gpath)));
    }
    return GitdirState::dir(std::move(gpath));
}

/// Path::starts_with, component-wise, so "/m/wx" does not start with "/m/w". C++: a
/// path method Rust has and this file (and its unit test) needs; declared in overlay.hpp
/// so the test checks the predicate resolves_inside uses.
bool path_starts_with(std::string_view path, std::string_view base) {
    std::vector<std::string> pc = path_components(path);
    std::vector<std::string> bc = path_components(base);
    if (bc.size() > pc.size()) {
        return false;
    }
    return std::equal(bc.begin(), bc.end(), pc.begin());
}

/// Whether PATH, with its symlinks resolved, is MOUNT or below it, decided without ever
/// looking anything up inside MOUNT: components are resolved one by one, and a prefix
/// that is (lexically) inside MOUNT answers yes before it is touched.
bool resolves_inside(std::string_view path, std::string_view mount) {
    const std::string mount_n = lexical_normalize(std::string(mount));
    std::vector<std::string> comps = path_components(lexical_normalize(std::string(path)));
    // todo is popped from the back, so it is filled in reverse order.
    std::vector<std::string> todo(comps.rbegin(), comps.rend());
    std::string cur = "/";
    int links = 0;
    while (!todo.empty()) {
        const std::string c = todo.back();
        todo.pop_back();
        if (c == "/") {
            cur = "/";
            continue;
        }
        if (c == "..") {
            path_pop(cur);
            continue;
        }
        const std::string next = path_join(cur, c);
        if (path_starts_with(next, mount_n)) {
            return true;
        }
        std::expected<std::string, int> target = sys::stdfs::read_link(next);
        if (target.has_value() && links < 40) {
            ++links;
            const std::string t = path_is_absolute(*target) ? *target : path_join(cur, *target);
            std::vector<std::string> tc = path_components(lexical_normalize(t));
            for (auto it = tc.rbegin(); it != tc.rend(); ++it) {
                todo.push_back(*it);
            }
            // A relative target was joined to CUR; an absolute one starts at /.
            cur = "/";
        } else {
            cur = next;
        }
    }
    return path_starts_with(cur, mount_n);
}

// ---------------------------------------------------------------------------
// trash_classifier
// ---------------------------------------------------------------------------

/// The classifying thread: woken after removals (and after a refusal), and every
/// CLASSIFY_RETRY while entries are unclassified.
void trash_classifier(std::shared_ptr<TrashShared> shared) {
    if (!shared->trash.has_value() || !shared->mountpoint.has_value()) {
        return;
    }
    const std::string trash = *shared->trash;
    const std::string mountpoint = *shared->mountpoint;
    bool refused_logged = false;
    TreeCache tree_cache;
    for (;;) {
        bool recheck = false;
        {
            std::unique_lock<std::mutex> w(shared->wake_mutex);
            if (!shared->wake.first) {
                bool unknown = false;
                {
                    std::lock_guard<std::mutex> guard(shared->entries_mutex);
                    unknown = shared->entries.has_value() &&
                              std::any_of(shared->entries->begin(), shared->entries->end(),
                                          [](const std::pair<const std::string, TrashEntry> &e) {
                                              return !e.second.class_.has_value();
                                          });
                }
                if (unknown) {
                    shared->cv.wait_for(w, CLASSIFY_RETRY);
                } else {
                    shared->cv.wait(w);
                }
            }
            recheck = shared->wake.second;
            shared->wake = {false, false};
        }
        // Every pass ends a round, classified or not (a waiting removal re-checks and
        // stops waiting).
        struct Round {
            TrashShared &shared;
            ~Round() {
                {
                    std::lock_guard<std::mutex> guard(shared.rounds_mutex);
                    ++shared.rounds;
                }
                shared.round_done.notify_all();
            }
        };
        // A round allocates (the todo list, the git output buffers, the path
        // strings), and this is a thread body: an exception escaping it would
        // reach the std::thread entry point and terminate the daemon, mounted
        // filesystem and all. A round that fails leaves its entries
        // unclassified -- the state they were already in, because `todo` holds
        // the ones without a class -- and the next wake retries them; the
        // round is still ended (Round is destroyed by the unwind), so a
        // removal waiting on round_done does not wait for a round that never
        // finished.
        try {
            // C++: Round stands in for the Rust guard whose Drop ends the round; it
            // is destroyed on every `continue` below, as in Rust.
            Round round{*shared};
            (void)round;
            std::vector<std::pair<std::string, std::string>> todo;
            {
                std::lock_guard<std::mutex> guard(shared->entries_mutex);
                if (!shared->entries.has_value()) {
                    continue;
                }
                for (const std::pair<const std::string, TrashEntry> &e : *shared->entries) {
                    if (!e.second.ready) {
                        continue;
                    }
                    if (!e.second.class_.has_value() ||
                        (recheck && e.second.class_ == TrashClass::Precious)) {
                        todo.emplace_back(e.first, e.second.rel);
                    }
                }
            }
            if (todo.empty()) {
                continue;
            }
            // git_dir=: the service's own git directory, never a path the client wrote;
            // absent (not created yet): nothing is in git.
            std::optional<GitdirState> state;
            if (shared->git_dir.has_value()) {
                std::expected<struct ::stat, int> m = sys::stdfs::metadata(*shared->git_dir);
                if (m.has_value() && S_ISDIR(m->st_mode)) {
                    state = GitdirState::dir(*shared->git_dir);
                } else {
                    state = GitdirState::none();
                }
            } else {
                state = trash_gitdir(shared->layers, mountpoint);
            }
            std::vector<std::optional<TrashClass>> classes;
            if (!state.has_value()) {
                continue;  // .git unreadable now: retried
            }
            if (state->kind == GitdirState::Kind::None) {
                classes.assign(todo.size(), TrashClass::Precious);
            } else if (state->kind == GitdirState::Kind::Refused) {
                if (!refused_logged) {
                    LOG_WARN("trash: {}; git is never run on it and every trash entry is precious",
                             state->text);
                    refused_logged = true;
                }
                classes.assign(todo.size(), TrashClass::Precious);
            } else {
                classes = trash_in_git(state->text, trash, todo, shared->git_refs, tree_cache);
            }
            std::lock_guard<std::mutex> guard(shared->entries_mutex);
            if (!shared->entries.has_value()) {
                continue;
            }
            for (std::size_t i = 0; i < todo.size(); ++i) {
                const std::optional<TrashClass> &c = classes[i];
                auto e = shared->entries->find(todo[i].first);
                if (c.has_value() && e != shared->entries->end()) {
                    if (e->second.class_ != c) {
                        e->second.class_ = c;
                        trash_store_class(trash, todo[i].first, *c);
                    }
                }
            }
        } catch (const std::exception &e) {
            LOG_WARN("trash: a classification round failed: {}; its entries stay unclassified "
                     "(retried)",
                     e.what());
        } catch (...) {
            LOG_WARN("trash: a classification round failed; its entries stay unclassified "
                     "(retried)");
        }
    }
}

// ---------------------------------------------------------------------------
// trash_in_git
// ---------------------------------------------------------------------------

/// For each entry (stamp, rel): Some(InGit) when the content of the kept file (`git
/// hash-object`) is the blob the tree of one of REFS (git_refs=, HEAD and the refs the
/// client declares durable) records at REL (`git ls-tree`): recoverable by a normal git
/// command from durable state. A blob merely present in the object store does not
/// count: `git gc` may remove it. Some(Precious) otherwise (also for non-regular
/// files); nullopt when git failed or timed out (retried later).
std::vector<std::optional<TrashClass>>
trash_in_git(std::string_view gitdir, std::string_view trash,
             const std::vector<std::pair<std::string, std::string>> &todo,
             const std::vector<std::string> &refs, TreeCache &cache) {
    std::vector<std::optional<TrashClass>> out(todo.size(), TrashClass::Precious);
    std::vector<std::size_t> idx;
    std::string input;
    for (std::size_t i = 0; i < todo.size(); ++i) {
        const std::string path = path_join(path_join(trash, todo[i].first), todo[i].second);
        const std::expected<struct ::stat, int> m = sys::stdfs::symlink_metadata(path);
        if (!m.has_value() && (m.error() == ENOENT || m.error() == ENOTDIR)) {
            // The entry is counted in the shared map before its directory and
            // file are created (trash_stage), and it can be evicted while the
            // classifier works.  A path that is not there is not precious: leave
            // it unknown so it is retried once the file exists (or stays gone).
            // Measured: with it classified precious, test-fix-F1-in-git.sh failed
            // with ENOSPC ("3 precious entries (300002 bytes ...)" and "recording
            // the class of ... failed (No such file or directory)").
            out[i] = std::nullopt;
            continue;
        }
        const bool regular = m.has_value() && S_ISREG(m->st_mode);
        if (!regular || path.find('\n') != std::string::npos) {
            continue;
        }
        input.append(path);
        input.push_back('\n');
        idx.push_back(i);
    }
    if (idx.empty()) {
        return out;
    }
    const std::string_view cwd = trash;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + GIT_LIMIT;
    const auto unknown = [&out, &idx] {
        for (const std::size_t i : idx) {
            out[i] = std::nullopt;
        }
    };
    const std::vector<std::string_view> hash_args = {"hash-object", "--no-filters",
                                                     "--stdin-paths"};
    std::expected<std::pair<int, std::string>, std::optional<int>> hashes_res =
        git_run(gitdir, cwd, hash_args, input, deadline);
    if (!hashes_res.has_value() || hashes_res->first != 0) {
        unknown();
        return out;
    }
    std::vector<std::string> hashes;
    {
        std::string_view rest = hashes_res->second;
        while (!rest.empty()) {
            const std::size_t nl = rest.find('\n');
            const std::string_view line = rest.substr(0, nl);
            if (!line.empty()) {
                hashes.emplace_back(line);
            }
            if (nl == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(nl + 1);
        }
    }
    if (hashes.size() != idx.size()) {
        unknown();
        return out;
    }
    // The tree of each durable ref now; a ref that does not exist records nothing.
    std::vector<std::string> trees;
    for (const std::string &r : refs) {
        const std::string spec = r + "^{tree}";
        const std::vector<std::string_view> args = {"rev-parse", "--verify", "-q", spec};
        std::expected<std::pair<int, std::string>, std::optional<int>> res =
            git_run(gitdir, cwd, args, std::string_view(), deadline);
        if (!res.has_value()) {
            unknown();  // Err(_)
            return out;
        }
        if (res->first == 0) {
            trees.emplace_back(trim_ascii(res->second));
        }
        // Ok(_): a ref that does not exist records nothing.
    }
    for (auto it = cache.begin(); it != cache.end();) {
        if (std::find(trees.begin(), trees.end(), it->first.first) == trees.end()) {
            it = cache.erase(it);
        } else {
            ++it;
        }
    }
    for (const std::string &tree : trees) {
        std::vector<const std::string *> missing;
        for (const std::size_t i : idx) {
            const std::string &rel = todo[i].second;
            if (cache.find({tree, rel}) == cache.end()) {
                missing.push_back(&rel);
            }
        }
        for (std::size_t off = 0; off < missing.size(); off += 256) {
            const std::size_t end = std::min(missing.size(), off + 256);
            std::vector<std::string_view> args = {"ls-tree", "-r", "-z", "--full-tree", tree,
                                                  "--"};
            for (std::size_t k = off; k < end; ++k) {
                args.push_back(*missing[k]);
            }
            std::expected<std::pair<int, std::string>, std::optional<int>> res =
                git_run_os(gitdir, cwd, args, std::string_view(), deadline);
            if (!res.has_value() || res->first != 0) {
                unknown();
                return out;
            }
            std::map<std::string, std::string> found;
            {
                std::string_view rest = res->second;
                while (!rest.empty()) {
                    const std::size_t z = rest.find('\0');
                    const std::string_view rec = rest.substr(0, z);
                    if (!rec.empty()) {
                        // "<mode> <type> <oid>\t<path>"
                        const std::size_t tab = rec.find('\t');
                        if (tab != std::string_view::npos) {
                            const std::vector<std::string_view> f =
                                split_spaces(rec.substr(0, tab));
                            if (f.size() >= 3 && f[1] == "blob") {
                                found[std::string(rec.substr(tab + 1))] = std::string(f[2]);
                            }
                        }
                    }
                    if (z == std::string_view::npos) {
                        break;
                    }
                    rest.remove_prefix(z + 1);
                }
            }
            for (std::size_t k = off; k < end; ++k) {
                const auto f = found.find(*missing[k]);
                cache[{tree, *missing[k]}] =
                    f == found.end() ? std::nullopt : std::optional<std::string>(f->second);
            }
        }
    }
    for (std::size_t k = 0; k < idx.size(); ++k) {
        const std::size_t i = idx[k];
        const std::string &rel = todo[i].second;
        bool in_git = false;
        for (const std::string &t : trees) {
            const auto f = cache.find({t, rel});
            if (f != cache.end() && f->second.has_value() && *f->second == hashes[k]) {
                in_git = true;
                break;
            }
        }
        out[i] = in_git ? TrashClass::InGit : TrashClass::Precious;
    }
    return out;
}

// ---------------------------------------------------------------------------
// git_run_os, git_run, shown_args, git_run_impl
// ---------------------------------------------------------------------------

/// git_run with arguments that need not be UTF-8 (paths).
std::expected<std::pair<int, std::string>, std::optional<int>>
git_run_os(std::string_view gitdir, std::string_view worktree,
           const std::vector<std::string_view> &args, std::string_view input,
           std::chrono::steady_clock::time_point deadline) {
    return git_run_impl(gitdir, worktree, args, input, deadline);
}

/// C++: &str and &OsStr arguments are both std::string_view here, so git_run and
/// git_run_os have the same body; both names are kept because Rust has both.
std::expected<std::pair<int, std::string>, std::optional<int>>
git_run(std::string_view gitdir, std::string_view worktree,
        const std::vector<std::string_view> &args, std::string_view input,
        std::chrono::steady_clock::time_point deadline) {
    return git_run_impl(gitdir, worktree, args, input, deadline);
}

/// The arguments of a git run, for a log line.
std::string shown_args(const std::vector<std::string_view> &args) {
    std::string out;
    bool first = true;
    for (const std::string_view a : args) {
        if (!first) {
            out.push_back(' ');
        }
        first = false;
        out.append(from_utf8_lossy(a));
    }
    return out;
}

/// Run git on GITDIR with work tree WORKTREE, INPUT on stdin, killed at DEADLINE.
/// Ok((exit code 0 or 1, stdout)); Err(Some(code)) when it failed, Err(None) when it did
/// not finish in time. Only the classifying thread runs git, never a request.
std::expected<std::pair<int, std::string>, std::optional<int>>
git_run_impl(std::string_view gitdir, std::string_view worktree,
             const std::vector<std::string_view> &args, std::string_view input,
             std::chrono::steady_clock::time_point deadline) {
    // A clean environment: no global or system config, no hooks, no fsmonitor, no lazy
    // fetch from a promisor remote, no replace refs. The repository's own config is
    // still read; only git_dir= (a service-owned directory) keeps that out of the
    // client's hands.
    std::vector<std::string> argv = {"-c", "core.hooksPath=/dev/null",
                                     "-c", "core.fsmonitor=false",
                                     "-c", "protocol.allow=never"};
    for (const std::string_view a : args) {
        argv.emplace_back(a);
    }
    const std::vector<std::pair<std::string, std::string>> env = {
        {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_CONFIG_SYSTEM", "/dev/null"},
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_NO_LAZY_FETCH", "1"},
        {"GIT_NO_REPLACE_OBJECTS", "1"},
        {"GIT_TERMINAL_PROMPT", "0"},
        {"GIT_DIR", std::string(gitdir)},
        {"GIT_OPTIONAL_LOCKS", "0"},
        {"GIT_LITERAL_PATHSPECS", "1"},
    };
    std::expected<sys::Spawned, int> child = sys::spawn_piped("git", argv, env, worktree);
    if (!child.has_value()) {
        LOG_WARN("trash: running git {} failed: {}", shown_args(args),
                 io_error_display(child.error()));
        return git_failed();
    }
    // Output is read on threads: a large listing must not block the child.
    if (!child->stdout_read.is_valid() || !child->stderr_read.is_valid()) {
        sys::kill(child->pid);
        (void)sys::wait(child->pid);
        return git_failed();
    }
    // C++: the buffers live in shared_ptrs because the reader threads are detached on
    // the timeout path (Rust drops the JoinHandle there, so the Vec is owned by the
    // thread); a std::thread that is neither joined nor detached terminates the process.
    //
    // Thread creation is the one std::thread step that throws without allocating
    // much (std::system_error, EAGAIN when the process is out of threads) and this
    // runs inside the classifier thread: the exception must become "git output
    // unavailable", not a terminated daemon. The reader body is guarded for the
    // same reason -- read_to_end grows a vector -- and a reader that fails leaves
    // its buffer empty, which the caller already treats as "no output".
    auto out_buf = std::make_shared<std::vector<uint8_t>>();
    auto err_buf = std::make_shared<std::vector<uint8_t>>();
    std::thread out_thread;
    std::thread err_thread;
    try {
        out_thread = std::thread([out_buf, fd = std::move(child->stdout_read)] {
            try {
                std::expected<std::vector<uint8_t>, int> b = sys::stdfs::read_to_end(fd.as_raw_fd());
                if (b.has_value()) {
                    *out_buf = std::move(*b);
                }
            } catch (...) {
                // The listing is lost; git itself is killed or reaped below.
            }
        });
        err_thread = std::thread([err_buf, fd = std::move(child->stderr_read)] {
            try {
                std::expected<std::vector<uint8_t>, int> b = sys::stdfs::read_to_end(fd.as_raw_fd());
                if (b.has_value()) {
                    *err_buf = std::move(*b);
                }
            } catch (...) {
            }
        });
    } catch (const std::exception &e) {
        // Kill the child first: a reader that did start returns at EOF.
        sys::kill(child->pid);
        (void)sys::wait(child->pid);
        if (out_thread.joinable()) {
            out_thread.join();
        }
        if (err_thread.joinable()) {
            err_thread.join();
        }
        LOG_WARN("trash: reading the output of git {} failed: {}; its entries stay unclassified",
                 shown_args(args), e.what());
        return git_failed();
    }
    if (child->stdin_write.is_valid()) {
        (void)sys::stdfs::write_all(child->stdin_write.as_raw_fd(), input);
    }
    // C++: dropping the write end closes it (Stdio::piped stdin dropped in Rust).
    child->stdin_write.reset();
    for (;;) {
        const std::expected<std::optional<int>, int> status = sys::try_wait(child->pid);
        if (status.has_value() && status->has_value()) {
            out_thread.join();
            err_thread.join();
            const int code = **status;
            if (code != 0 && code != 1) {
                const std::string_view err_view(reinterpret_cast<const char *>(err_buf->data()),
                                                err_buf->size());
                LOG_WARN("trash: git {} exited {}: {}", shown_args(args), code,
                         trim_rust_str(from_utf8_lossy(err_view)));
                return std::unexpected<std::optional<int>>(std::optional<int>(code));
            }
            return std::make_pair(code, std::string(out_buf->begin(), out_buf->end()));
        }
        if (status.has_value() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        sys::kill(child->pid);
        (void)sys::wait(child->pid);
        // Rust: format!("trash: git {} did not finish within {:?}", args, GIT_LIMIT).
        // duration_debug() already renders Rust's Debug of the Duration, so the
        // spec is {}: dbg() would render a std::string the way Rust's {:?} of a
        // str does, with quotes, which a Duration's Debug does not have -- and
        // GCC 13/14 reject {:?} in a std::format string outright.
        LOG_WARN("trash: git {} did not finish within {}; its entries stay unclassified",
                 shown_args(args), duration_debug(GIT_LIMIT));
        out_thread.detach();
        err_thread.detach();
        return std::unexpected(std::optional<int>(std::nullopt));
    }
}

// ---------------------------------------------------------------------------
// TRASH_SEQ, stamp_seq
// ---------------------------------------------------------------------------

std::optional<uint64_t> stamp_seq(std::string_view stamp) {
    const std::size_t dash = stamp.find('-');
    if (dash == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view s = stamp.substr(dash + 1);
    // Rust: u64::from_str, an optional leading '+' and then digits.
    if (!s.empty() && s[0] == '+') {
        s.remove_prefix(1);
    }
    if (s.empty()) {
        return std::nullopt;
    }
    uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const auto d = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10) {
            return std::nullopt;
        }
        v = v * 10 + d;
    }
    return v;
}

// ---------------------------------------------------------------------------
// TRASH_CLASS_XATTR, class_name, trash_store_class, trash_load_class
// ---------------------------------------------------------------------------

std::string_view class_name(TrashClass class_) {
    switch (class_) {
    case TrashClass::InGit:
        return "in-git";
    case TrashClass::Precious:
        return "precious";
    }
    return "";
}

void trash_store_class(std::string_view trash, std::string_view stamp, TrashClass class_) {
    const std::string path = path_join(trash, stamp);
    std::expected<void, FsError> r =
        sys::lsetxattr(path, TRASH_CLASS_XATTR, class_name(class_), 0);
    if (!r.has_value()) {
        LOG_WARN("trash: recording the class of {} failed ({}); after a remount it is "
                 "classified again",
                 stamp, io_error_display(r.error().err));
    }
}

std::optional<TrashClass> trash_load_class(std::string_view dir) {
    std::array<uint8_t, 16> buf{};
    std::expected<std::size_t, FsError> n =
        sys::lgetxattr(dir, TRASH_CLASS_XATTR, buf.data(), buf.size());
    if (!n.has_value()) {
        return std::nullopt;
    }
    const std::string_view v(reinterpret_cast<const char *>(buf.data()), *n);
    if (v == "in-git") {
        return TrashClass::InGit;
    }
    if (v == "precious") {
        return TrashClass::Precious;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// trash_load, trash_scan
// ---------------------------------------------------------------------------

/// The trash's entries (<ns>-<seq> directories): their bytes, the path of the file each
/// keeps (bytes) and the class recorded on it. The stamp sequence continues after the
/// highest one kept.
TrashEntries trash_load(std::string_view trash) {
    const TrashEntries scanned = trash_scan(trash);
    std::optional<uint64_t> highest;
    for (const std::pair<const std::string, TrashEntry> &e : scanned) {
        const std::optional<uint64_t> s = stamp_seq(e.first);
        if (s.has_value() && (!highest.has_value() || *s > *highest)) {
            highest = s;
        }
    }
    const uint64_t next = highest.has_value() ? *highest + 1 : 0;
    // Rust: TRASH_SEQ.fetch_max(next, Relaxed). C++: std::atomic::fetch_max is C++26,
    // so the same atomic maximum is a compare-exchange loop.
    uint64_t seen = TRASH_SEQ.load(std::memory_order_relaxed);
    while (seen < next &&
           !TRASH_SEQ.compare_exchange_weak(seen, next, std::memory_order_relaxed)) {
    }
    return scanned;
}

namespace {

/// trash_scan's walk: the bytes below BASE under DIR, and the first file met, relative
/// to BASE.
uint64_t scan_walk(std::string_view base, std::string_view dir, std::optional<std::string> &rel) {
    std::expected<std::vector<sys::stdfs::DirEntry>, int> rd = sys::stdfs::read_dir(dir);
    if (!rd.has_value()) {
        return 0;
    }
    uint64_t sum = 0;
    for (const sys::stdfs::DirEntry &e : *rd) {
        // Rust: e.metadata() on the DirEntry, which is lstat -- symlink_metadata here,
        // so a symlink in the trash counts as its own length, never as its target.
        const std::expected<struct ::stat, int> m = sys::stdfs::symlink_metadata(e.path);
        if (m.has_value() && S_ISDIR(m->st_mode)) {
            sum += scan_walk(base, e.path, rel);
        } else if (m.has_value()) {
            if (!rel.has_value()) {
                rel = path_strip_prefix(e.path, base);
            }
            sum += static_cast<uint64_t>(m->st_size);
        }
    }
    return sum;
}

}  // namespace

TrashEntries trash_scan(std::string_view trash) {
    TrashEntries out;
    std::expected<std::vector<sys::stdfs::DirEntry>, int> rd = sys::stdfs::read_dir(trash);
    if (!rd.has_value()) {
        return out;
    }
    for (const sys::stdfs::DirEntry &e : *rd) {
        if (!is_valid_utf8(e.name)) {
            continue;  // Rust: e.file_name().to_str(), None for invalid UTF-8
        }
        std::optional<std::string> rel;
        const uint64_t bytes = scan_walk(e.path, e.path, rel);
        const std::optional<TrashClass> class_ = trash_load_class(e.path);
        TrashEntry entry;
        entry.bytes = bytes;
        entry.rel = rel.has_value() ? std::move(*rel) : std::string();
        entry.class_ = class_;
        out.emplace(e.name, std::move(entry));
    }
    return out;
}

}  // namespace ovl
