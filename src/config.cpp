// SPDX-License-Identifier: GPL-2.0-or-later
//
// CLI option parsing. Replicates the exact -o key=value syntax from the C version.

#include "config.hpp"

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>
#include <system_error>
#include <utility>

#include "log.hpp"
#include "mapping.hpp"
#include "util.hpp"

namespace ovl {

// FUSE mount options that are passed through to the kernel.
const char *const FUSE_PASSTHROUGH_OPTS[21] = {
    "allow_root",   "default_permissions",
    "allow_other",  "auto_unmount",
    "suid",         "nosuid",
    "dev",          "nodev",
    "exec",         "noexec",
    "atime",        "noatime",
    "diratime",     "nodiratime",
    "splice_write", "splice_read",
    "splice_move",  "kernel_cache",
    "max_write",    "ro",
    "rw",
};

namespace {

bool is_passthrough(std::string_view key) {
    // C++: the count is sizeof, never a literal: a table declared one element
    //      too long is zero-filled, and a null entry read as a string_view
    //      crashes (measured). 21 entries, as in config.rs.
    constexpr size_t count = sizeof(FUSE_PASSTHROUGH_OPTS) / sizeof(FUSE_PASSTHROUGH_OPTS[0]);
    for (size_t i = 0; i < count; ++i) {
        if (key == FUSE_PASSTHROUGH_OPTS[i]) {
            return true;
        }
    }
    return false;
}

// C++: Rust's integer parsers (std::str::FromStr for i32/u32/u64/usize) accept
//      a grammar that neither std::from_chars nor strtol shares: a leading '+'
//      is allowed, a leading '-' is not for the unsigned types (not even "-0"),
//      and nothing (no space) may precede or follow the digits. Measured against
//      a Rust probe (logs/rustharness/probe.rs); the C++ accepts and rejects the
//      same strings, and no error text distinguishes them.

template <typename T> std::optional<T> parse_uint(std::string_view s) {
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
    }
    uint64_t v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || s.empty() || ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    if (v > static_cast<uint64_t>(std::numeric_limits<T>::max())) {
        return std::nullopt;
    }
    return static_cast<T>(v);
}

std::optional<int32_t> parse_i32(std::string_view s) {
    bool negative = false;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
        negative = s.front() == '-';
        s.remove_prefix(1);
    }
    // The magnitude is read unsigned: |i32::MIN| does not fit an int32_t.
    uint64_t magnitude = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), magnitude);
    if (ec != std::errc{} || s.empty() || ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    constexpr uint64_t pos_limit = static_cast<uint64_t>(2147483647);
    if (magnitude > (negative ? pos_limit + 1 : pos_limit)) {
        return std::nullopt;
    }
    const int64_t v = negative ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
    return static_cast<int32_t>(v);
}

/// std::str::FromStr for f64, over the grammar Rust accepts: a leading '+' or
/// '-', digits with an optional fraction, an optional exponent, and the words
/// inf/infinity/NaN (case-sensitive); no hex, no spaces, no trailing text.
/// The value is the correctly rounded one (std::from_chars, as in Rust).
std::optional<double> parse_f64(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    const bool negative = s.front() == '-';
    const std::string_view t = (s.front() == '+' || s.front() == '-') ? s.substr(1) : s;
    auto saturate = [negative] {
        return negative ? -std::numeric_limits<double>::infinity()
                        : std::numeric_limits<double>::infinity();
    };
    // f64::from_str compares the words with eq_ignore_ascii_case (measured:
    // logs/rustharness/nan.rs accepts "NAN", "Inf", "INFINITY", "-nan").
    const auto lower = [](std::string_view w) {
        std::string out(w);
        for (char &ch : out) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        return out;
    };
    const std::string word = lower(t);
    if (word == "inf" || word == "infinity") {
        return saturate();
    }
    if (word == "nan") {
        return std::numeric_limits<double>::quiet_NaN();
    }
    size_t i = 0;
    auto skip_digits = [&t, &i] {
        const size_t start = i;
        while (i < t.size() && t[i] >= '0' && t[i] <= '9') {
            ++i;
        }
        return i - start;
    };
    size_t digits_seen = skip_digits();
    if (i < t.size() && t[i] == '.') {
        ++i;
        digits_seen += skip_digits();
    }
    if (digits_seen == 0) {
        return std::nullopt;
    }
    if (i < t.size() && (t[i] == 'e' || t[i] == 'E')) {
        ++i;
        if (i < t.size() && (t[i] == '+' || t[i] == '-')) {
            ++i;
        }
        if (skip_digits() == 0) {
            return std::nullopt;
        }
    }
    if (i != t.size()) {
        return std::nullopt;
    }
    // The text is now known to be digits[.digits][e[+-]digits]; strtod returns
    // the correctly rounded value, +-HUGE_VAL for a magnitude out of range (as
    // Rust's dec2flt returns +-inf).
    const std::string text(s);
    double v = std::strtod(text.c_str(), nullptr);
    return v;
}

/// std::path::Path::is_absolute(): a leading '/'.
bool path_is_absolute(std::string_view p) { return !p.empty() && p.front() == '/'; }

/// println!("{}", fmt::format(fmt, args)...).
void println(const std::string &s) {
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
}

} // namespace

OverlayConfig::OverlayConfig()
    : timeout(1'000'000'000.0), xattr_permissions(0), nfs_filehandles(0), threaded(false),
      fsync(true), fast_ino_check(false), writeback(true), disable_xattrs(false),
      verify_cost(false), threads(0), git_refs{"HEAD"}, classify_wait(10.0), trash_max(0),
      max_upper_bytes(0), debug(false), foreground(false), squash_to_root(false), ino_t_32(false),
      static_nlink(false), private_lower_links(false), volatile_mode(false), noacl(false),
      euid(static_cast<uint32_t>(::geteuid())) {}

/// Parse command-line arguments, replicating the C version's behavior exactly.
///
/// Syntax: fuse-overlayfs [-f] [-d] [-o OPT[,OPT2,...]] MOUNTPOINT
std::expected<OverlayConfig, ParseExit> parse_args(const std::vector<std::string> &args) {
    OverlayConfig config;

    // Inject defaults based on euid (same as get_new_args in C)
    if (config.euid == 0) {
        for (const char *opt : {"default_permissions", "allow_other", "suid", "noatime"}) {
            config.fuse_options.emplace_back(opt);
        }
    } else {
        for (const char *opt : {"default_permissions", "noatime"}) {
            config.fuse_options.emplace_back(opt);
        }
    }

    size_t i = 1; // skip argv[0]
    while (i < args.size()) {
        const std::string &arg = args[i];

        if (arg == "-f") {
            config.foreground = true;
            config.fuse_options.emplace_back("fsname=fuse-overlayfs");
            i += 1;
            continue;
        }

        if (arg == "-d" || arg == "--debug") {
            config.debug = true;
            config.foreground = true;
            config.fuse_options.emplace_back("debug");
            i += 1;
            continue;
        }

        // C++: config.rs prints and calls std::process::exit(0) here; the library
        //      reports the request instead, at this same position in the loop.
        if (arg == "--help" || arg == "-h") {
            return std::unexpected(HelpRequest{});
        }

        if (arg == "--version" || arg == "-V") {
            return std::unexpected(VersionRequest{});
        }

        if (arg == "-o") {
            i += 1;
            if (i >= args.size()) {
                // C++: Rust exits the process here; a library returns the error
                //      and main prints it like every other parse error.
                return std::unexpected(ParseMessage{"missing argument for -o"});
            }
            auto r = parse_option_string(args[i], config);
            if (!r) {
                return std::unexpected(ParseMessage{std::move(r.error())});
            }
            i += 1;
            continue;
        }

        if (std::string_view(arg).starts_with("-o")) {
            auto r = parse_option_string(std::string_view(arg).substr(2), config);
            if (!r) {
                return std::unexpected(ParseMessage{std::move(r.error())});
            }
            i += 1;
            continue;
        }

        if (arg.starts_with('-')) {
            LOG_WARN("unknown argument ignored: {}", arg);
            i += 1;
            continue;
        }

        // Non-option argument = mountpoint
        config.mountpoint = arg;
        i += 1;
    }

    // Post-processing: parse mappings
    if (config.uid_str) {
        auto m = mapping::parse_mappings(*config.uid_str);
        if (!m) {
            return std::unexpected(ParseMessage{std::move(m.error())});
        }
        config.uid_mappings = std::move(*m);
    }
    if (config.gid_str) {
        auto m = mapping::parse_mappings(*config.gid_str);
        if (!m) {
            return std::unexpected(ParseMessage{std::move(m.error())});
        }
        config.gid_mappings = std::move(*m);
    }

    // A 30-bit path hash collides among tens of thousands of files.
    if (config.private_lower_links && config.ino_t_32) {
        return std::unexpected(ParseMessage{
            "private_lower_links cannot be combined with ino32_t (its path-derived inode numbers "
            "need 64 bits)"});
    }

    // volatile is alias for fsync=0
    if (config.volatile_mode) {
        config.fsync = false;
    }

    // verify_cost: the verification-folder profile. Applied last, so it
    // wins over timeout=/writeback= on the same command line.
    if (config.verify_cost) {
        config.timeout = 60.0;
        config.writeback = false;
    }

    // control: see the option's declaration.
    if (config.control) {
        config.writeback = false;
    }
    if ((config.control || config.restore) && !config.upperdir) {
        return std::unexpected(ParseMessage{"control and restore need an upperdir"});
    }

    // Parse timeout from string if provided
    // (the C code stores it as a string via fuse_opt, then calls atof)

    return config;
}

/// Parse a comma-separated option string (from -o opt1,opt2,key=val,...).
std::expected<void, std::string> parse_option_string(std::string_view opts, OverlayConfig &config) {
    for (const auto &opt : split_options(opts)) {
        auto r = parse_single_option(opt, config);
        if (!r) {
            return r;
        }
    }
    return {};
}

/// Split option string on commas, respecting backslash escaping and quoted strings.
std::vector<std::string> split_options(std::string_view s) {
    std::vector<std::string> result;
    std::string current;
    size_t pos = 0;
    bool in_quotes = false;

    while (pos < s.size()) {
        const char c = s[pos];
        pos += 1;
        if (c == '\\') {
            if (pos < s.size()) {
                current.push_back(c);
                current.push_back(s[pos]);
                pos += 1;
            }
        } else if (c == '"') {
            in_quotes = !in_quotes;
            current.push_back(c);
        } else if (c == ',' && !in_quotes) {
            if (!current.empty()) {
                result.push_back(std::move(current));
                current.clear();
            }
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        result.push_back(std::move(current));
    }
    return result;
}

/// Unescape backslash sequences in path values (e.g., \: → :).
std::string unescape_path(std::string_view s) {
    std::string result;
    result.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        const char c = s[pos];
        pos += 1;
        if (c == '\\') {
            if (pos < s.size()) {
                result.push_back(s[pos]);
                pos += 1;
            } else {
                result.push_back(c);
            }
        } else {
            result.push_back(c);
        }
    }
    return result;
}

namespace {

/// Rust's p.split('/').filter(|c| !c.is_empty() && *c != ".").collect::<Vec<_>>().join("/"):
/// the components of P that are neither empty nor '.', joined by '/'.
std::string normalized_slash(std::string_view p) {
    std::string out;
    size_t start = 0;
    while (true) {
        const size_t pos = p.find('/', start);
        const size_t end = pos == std::string_view::npos ? p.size() : pos;
        const std::string_view c = p.substr(start, end - start);
        if (!c.empty() && c != ".") {
            if (!out.empty()) {
                out += '/';
            }
            out += c;
        }
        if (pos == std::string_view::npos) {
            break;
        }
        start = pos + 1;
    }
    return out;
}

/// Rust's str::split(':'): every piece, empty ones included ("" -> [""]).
std::vector<std::string_view> split_colon_all(std::string_view s) {
    std::vector<std::string_view> out;
    size_t start = 0;
    while (true) {
        const size_t pos = s.find(':', start);
        out.push_back(s.substr(start, pos == std::string_view::npos ? pos : pos - start));
        if (pos == std::string_view::npos) {
            break;
        }
        start = pos + 1;
    }
    return out;
}

/// Split at ':' keeping the non-empty pieces.
std::vector<std::string_view> split_colon(std::string_view s) {
    std::vector<std::string_view> out;
    size_t start = 0;
    while (true) {
        const size_t pos = s.find(':', start);
        const std::string_view p =
            s.substr(start, pos == std::string_view::npos ? pos : pos - start);
        if (!p.empty()) {
            out.push_back(p);
        }
        if (pos == std::string_view::npos) {
            break;
        }
        start = pos + 1;
    }
    return out;
}

} // namespace

/// Parse a single key=value or key option.
std::expected<void, std::string> parse_single_option(std::string_view opt, OverlayConfig &config) {
    // Handle key=value options
    const std::string_view key = opt.substr(0, opt.find('='));
    if (key.size() != opt.size()) {
        const std::string_view value = opt.substr(key.size() + 1);
        if (key == "lowerdir") {
            config.lowerdir = value;
        } else if (key == "upperdir") {
            config.upperdir = unescape_path(value);
        } else if (key == "workdir") {
            config.workdir = unescape_path(value);
        } else if (key == "redirect_dir") {
            config.redirect_dir = value;
        } else if (key == "context") {
            config.context = value;
        } else if (key == "uidmapping") {
            config.uid_str = value;
        } else if (key == "gidmapping") {
            config.gid_str = value;
        } else if (key == "timeout") {
            const auto v = parse_f64(value);
            if (!v) {
                return std::unexpected(std::format("invalid timeout value: {}", value));
            }
            config.timeout = *v;
        } else if (key == "threaded") {
            const auto v = parse_i32(value);
            if (!v) {
                return std::unexpected(std::format("invalid threaded value: {}", value));
            }
            config.threaded = *v != 0;
        } else if (key == "fsync" || key == "sync") {
            const auto v = parse_i32(value);
            if (!v) {
                return std::unexpected(std::format("invalid fsync value: {}", value));
            }
            config.fsync = *v != 0;
        } else if (key == "fast_ino" || key == "fast_ino_check") {
            const auto v = parse_i32(value);
            if (!v) {
                return std::unexpected(std::format("invalid fast_ino value: {}", value));
            }
            config.fast_ino_check = *v != 0;
        } else if (key == "writeback") {
            const auto v = parse_i32(value);
            if (!v) {
                return std::unexpected(std::format("invalid writeback value: {}", value));
            }
            config.writeback = *v != 0;
        } else if (key == "noxattrs") {
            const auto v = parse_i32(value);
            if (!v) {
                return std::unexpected(std::format("invalid noxattrs value: {}", value));
            }
            config.disable_xattrs = *v != 0;
        } else if (key == "plugins") {
            config.plugins = value;
        } else if (key == "xattr_permissions") {
            const auto v = parse_i32(value);
            if (!v) {
                return std::unexpected(std::format("invalid xattr_permissions value: {}", value));
            }
            config.xattr_permissions = *v;
        } else if (key == "trash") {
            if (!value.starts_with('/')) {
                return std::unexpected(
                    std::format("invalid trash value: {} (an absolute directory)", value));
            }
            config.trash = value;
        } else if (key == "lockfile") {
            if (!value.starts_with('/')) {
                return std::unexpected(
                    std::format("invalid lockfile value: {} (an absolute path)", value));
            }
            config.lockfile = value;
        } else if (key == "control" || key == "restore") {
            if (!value.starts_with('/')) {
                return std::unexpected(
                    std::format("invalid {} value: {} (an absolute path)", key, value));
            }
            (key == "control" ? config.control : config.restore) = value;
        } else if (key == "trash_max") {
            const auto v = parse_uint<uint64_t>(value);
            if (!v) {
                return std::unexpected(std::format("invalid trash_max value: {} (bytes)", value));
            }
            config.trash_max = *v;
        } else if (key == "trash_exclude") {
            // An empty value is one empty prefix, not zero prefixes: Rust's
            // str::split(':') yields "" for "", and the prefix is then refused.
            std::vector<std::string> prefixes;
            for (const auto &p : split_colon_all(value)) {
                // norm: the components of p that are neither empty nor '.'
                const auto norm = normalized_slash(p);
                if (norm.empty()) {
                    return std::unexpected(std::format(
                        "invalid trash_exclude value: {} (prefix {} is empty or the mount root; "
                        "':'-separated paths below the root)",
                        value, ovl::dbg(p)));
                }
                prefixes.push_back(std::move(norm));
            }
            config.trash_exclude = std::move(prefixes);
        } else if (key == "max_upper_bytes") {
            const auto v = parse_uint<uint64_t>(value);
            if (!v) {
                return std::unexpected(
                    std::format("invalid max_upper_bytes value: {} (bytes)", value));
            }
            config.max_upper_bytes = *v;
        } else if (key == "classify_wait") {
            // v.is_finite() && *v >= 0.0 && *v <= 3600.0: NaN already fails both comparisons.
            const auto parsed = parse_f64(value);
            if (!parsed || !(std::isfinite(*parsed) && *parsed >= 0.0 && *parsed <= 3600.0)) {
                return std::unexpected(
                    std::format("invalid classify_wait value: {} (seconds, 0-3600)", value));
            }
            config.classify_wait = *parsed;
        } else if (key == "git_refs") {
            std::vector<std::string> refs;
            for (const auto &r : split_colon(value)) {
                refs.emplace_back(r);
            }
            config.git_refs = std::move(refs);
            if (config.git_refs.empty() ||
                std::any_of(config.git_refs.begin(), config.git_refs.end(),
                            [](const std::string &r) { return r.starts_with('-'); })) {
                return std::unexpected(
                    std::format("invalid git_refs value: {} (refs, ':'-separated)", value));
            }
        } else if (key == "protect") {
            std::vector<std::string> names;
            for (const auto &n : split_colon(value)) {
                names.emplace_back(n);
            }
            config.protect = std::move(names);
            // n.split(|b| *b == b'/').any(|c| c.is_empty() || c == b"." || c == b"..")
            bool bad = false;
            for (const auto &n : config.protect) {
                size_t start = 0;
                while (true) {
                    const size_t pos = n.find('/', start);
                    const size_t end = pos == std::string::npos ? n.size() : pos;
                    const std::string_view c = std::string_view(n).substr(start, end - start);
                    if (c.empty() || c == "." || c == "..") {
                        bad = true;
                    }
                    if (pos == std::string::npos) {
                        break;
                    }
                    start = pos + 1;
                }
            }
            if (bad) {
                return std::unexpected(std::format(
                    "invalid protect value: {} (paths below the root, ':'-separated)", value));
            }
        } else if (key == "git_dir") {
            if (!path_is_absolute(value)) {
                return std::unexpected(
                    std::format("invalid git_dir value: {} (an absolute path)", value));
            }
            config.git_dir = value;
        } else if (key == "threads") {
            const auto parsed = parse_uint<size_t>(value);
            if (!parsed || !(*parsed > 0 && *parsed <= 1024)) {
                return std::unexpected(std::format("invalid threads value: {} (1-1024)", value));
            }
            config.threads = *parsed;
        } else if (key == "squash_to_uid") {
            const auto v = parse_uint<uint32_t>(value);
            if (!v) {
                return std::unexpected(std::format("invalid squash_to_uid value: {}", value));
            }
            config.squash_to_uid = *v;
        } else if (key == "squash_to_gid") {
            const auto v = parse_uint<uint32_t>(value);
            if (!v) {
                return std::unexpected(std::format("invalid squash_to_gid value: {}", value));
            }
            config.squash_to_gid = *v;
        } else if (key == "xino") {
            if (value == "off") {
                config.nfs_filehandles = 0;
            } else if (value == "auto") {
                config.nfs_filehandles = 1;
            } else if (value == "on") {
                config.nfs_filehandles = 2;
            } else {
                return std::unexpected(std::format("invalid xino value: {}", value));
            }
        } else if (is_passthrough(key)) {
            // Check if it's a FUSE passthrough option with a value
            config.fuse_options.emplace_back(opt);
        } else {
            // An option this binary does not know (protect= on an older build)
            // must not be ignored: the caller relies on it.
            return std::unexpected(std::format("unknown option: {}", opt));
        }
        return {};
    }

    // Handle flag options (no value)
    if (opt == "debug") {
        config.debug = true;
        config.foreground = true;
        config.fuse_options.emplace_back("debug");
    } else if (opt == "squash_to_root") {
        config.squash_to_root = true;
    } else if (opt == "ino32_t") {
        config.ino_t_32 = true;
    } else if (opt == "static_nlink") {
        config.static_nlink = true;
    } else if (opt == "private_lower_links") {
        config.private_lower_links = true;
    } else if (opt == "volatile") {
        config.volatile_mode = true;
    } else if (opt == "noacl") {
        config.noacl = true;
    } else if (opt == "verify_cost") {
        config.verify_cost = true;
    } else if (is_passthrough(opt)) {
        config.fuse_options.emplace_back(opt);
    } else {
        return std::unexpected(std::format("unknown option: {}", opt));
    }

    return {};
}

/// Split lowerdir string on colons, handling backslash-escaped colons (\:)
/// and plugin syntax (//plugin_name/data/path).
std::vector<std::string> parse_lowerdir(std::string_view lowerdir) {
    std::vector<std::string> result;
    std::string current;
    size_t pos = 0;

    while (pos < lowerdir.size()) {
        const char c = lowerdir[pos];
        pos += 1;
        if (c == '\\') {
            if (pos < lowerdir.size()) {
                const char next = lowerdir[pos];
                if (next == ':') {
                    // Escaped colon -> literal colon in path
                    current.push_back(':');
                    pos += 1;
                } else {
                    current.push_back(c);
                }
            } else {
                current.push_back(c);
            }
        } else if (c == ':') {
            if (!current.empty()) {
                result.push_back(std::move(current));
                current.clear();
            }
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        result.push_back(std::move(current));
    }
    return result;
}

/// Check if a lowerdir path uses the plugin syntax: //plugin_name/data/path
std::optional<std::pair<std::string_view, std::string_view>>
parse_plugin_path(std::string_view path) {
    if (!path.starts_with("//")) {
        return std::nullopt;
    }
    const std::string_view rest = path.substr(2);
    // Find the next // which separates plugin opaque data from path
    const size_t pos = rest.find("//");
    if (pos != std::string_view::npos) {
        const std::string_view plugin_opaque = rest.substr(0, pos);
        const std::string_view data_path = rest.substr(pos + 2);
        return std::pair{plugin_opaque, data_path};
    }
    // Only plugin opaque, no separate path
    return std::pair{rest, std::string_view{}};
}

void print_help(std::string_view program) {
    println(std::format("usage: {} [options] <mountpoint>", program));
    println("");
    println("Options:");
    println("    -o lowerdir=DIR[:DIR...]   lower directories (required)");
    println("    -o upperdir=DIR            upper directory");
    println("    -o classify_wait=SECS      trash: wait for pending classification before ENOSPC "
            "(default: 10)");
    println("    -o trash_exclude=P[:P...] trash: paths below these prefixes are never kept");
    println(
        "    -o git_refs=REF[:REF...]   refs whose trees make trash content evictable (default: "
        "HEAD)");
    println("    -o git_dir=DIR             trash: the git directory the classifier uses (not the "
            "root .git)");
    println("    -o protect=P[:P...]        paths (and all below) that cannot be changed; * and ** "
            "match names");
    println("    -o max_upper_bytes=N       bytes the upper may allocate; growth beyond fails with "
            "ENOSPC (0: no limit)");
    println("    -o workdir=DIR             work directory");
    println("    -o control=SOCKET          take snapshot requests on this unix socket");
    println("    -o restore=DIR             fill the empty upperdir from this snapshot first");
    println("    -o uidmapping=A:B:C[:...]  UID mapping");
    println("    -o gidmapping=A:B:C[:...]  GID mapping");
    println("    -o timeout=SECS            entry/attr timeout (default: 1000000000)");
    println(
        "    -o verify_cost             verification build profile: timeout=60, writeback=0, no "
        "passthrough");
    println("    -o squash_to_root          squash all UIDs/GIDs to root");
    println("    -o squash_to_uid=UID       squash all UIDs to UID");
    println("    -o squash_to_gid=GID       squash all GIDs to GID");
    println("    -o threads=N               FUSE worker threads (default: 8)");
    println("    -o xattr_permissions=MODE  xattr permission mode (0, 1, 2)");
    println("    -o static_nlink            use static nlink=1");
    println("    -o private_lower_links     lower regular files: nlink 1, st_ino from the path");
    println("    -o noacl                   disable ACL support");
    println(
        "    -o auto_unmount            unmount when the process exits (requires allow_other or "
        "allow_root)");
    println("    -o xino=off|auto|on        NFS file handles mode");
    println("    -o volatile                disable fsync");
    println("    -o plugins=PATH            plugin shared objects");
    println("    --snapshot SOCKET DIR      copy the upper of the mount with control=SOCKET to DIR");
    println("    -f                         foreground mode");
    println("    -d, --debug                debug mode");
    println("    -h, --help                 show this help");
    println("    -V, --version              show version");
}

void print_version() { println(std::format("fuse-overlayfs: version {}", "2.0.0")); }

} // namespace ovl
