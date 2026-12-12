// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the logging setup of src/main.rs (env_logger 0.11.9 + log 0.4.29).

#include "log.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace ovl::log {
namespace {

/// Rust: `env_filter::Directive` -- a name (None = every target) and a level.
struct Directive {
    std::optional<std::string> name;
    Level level;
};

/// The filter, rebuilt whenever the directives change.  Immutable once built,
/// so a record can be classified without taking a lock.
struct Config {
    /// Rust: env_filter's directives, sorted by name length (stable, so equal
    /// lengths keep insertion order); a record walks it backwards, i.e. the
    /// longest directive name that is a prefix of the target wins.
    std::vector<Directive> directives;
    /// Rust: `log::max_level()`, the highest level any directive allows.
    Level max_level;
};

Config build_config(const std::vector<Directive> &directives) {
    Config cfg;
    cfg.directives = directives;
    if (cfg.directives.empty()) {
        // Rust: `Filter::build` adds a global Error directive when the builder
        // has none.
        cfg.directives.push_back(Directive{std::nullopt, Level::Error});
    }
    std::stable_sort(
        cfg.directives.begin(), cfg.directives.end(), [](const Directive &a, const Directive &b) {
            return a.name.value_or(std::string()).size() < b.name.value_or(std::string()).size();
        });
    cfg.max_level = Level::Off;
    for (const Directive &d : cfg.directives) {
        if (static_cast<int>(d.level) > static_cast<int>(cfg.max_level)) {
            cfg.max_level = d.level;
        }
    }
    return cfg;
}

struct State {
    std::mutex config_mutex;
    std::vector<Directive> directives;
    /// The built filter. Guarded by config_mutex: a plain shared_ptr, not a
    /// std::atomic<std::shared_ptr<...>>, because libc++ does not have the
    /// atomic specialization at all (the log must build there too) -- and
    /// because the level check must not pay for an atomic shared_ptr load.
    std::shared_ptr<const Config> config;
    /// `Config::max_level` as a plain atomic, the way Rust's log crate keeps
    /// `log::max_level()` in a `static AtomicUsize` (log-0.4.29/src/lib.rs:458,
    /// stored with Ordering::Relaxed): the level check runs on every LOG_*
    /// macro (a dozen times per FUSE request) and loading it must not be a
    /// lock. MEASURED (perf, daemon under 32 concurrent clients): loading the
    /// atomic shared_ptr was 2.9% of the daemon's user-space cycles and
    /// `enabled` a further 0.9%, because every level check serialised 33
    /// threads on one 16-byte line; with this mirror the same create benchmark
    /// runs 4430 -> 5680 ops/s (reports/opt.md). `install_locked()` stores this
    /// before the shared_ptr it mirrors leaves its critical section; `unbuilt`
    /// means "no filter yet" and sends the reader down current_config() once,
    /// which builds it from RUST_LOG.
    static constexpr int unbuilt = -1;
    std::atomic<int> max_level{unbuilt};

    std::mutex sink_mutex;
    int sink = STDERR_FILENO;
    Format format = Format::Prefix;
};

State &state() {
    static State s;
    return s;
}

/// Builds the filter from the directives and publishes it. The caller holds
/// config_mutex. The level mirror is stored first, so a reader that has seen
/// the new level is guaranteed the config behind it is the one that produced
/// it (the two are only ever read together by the slow path).
const Config &install_locked(State &s) {
    s.config = std::make_shared<const Config>(build_config(s.directives));
    s.max_level.store(static_cast<int>(s.config->max_level), std::memory_order_relaxed);
    return *s.config;
}

void rebuild() {
    State &s = state();
    std::lock_guard<std::mutex> guard(s.config_mutex);
    (void)install_locked(s);
}

std::shared_ptr<const Config> current_config() {
    State &s = state();
    std::lock_guard<std::mutex> guard(s.config_mutex);
    if (!s.config) {
        (void)install_locked(s);
    }
    return s.config;
}

/// Rust: `env_filter::enabled` -- walk the sorted directives backwards and the
/// first one whose name is a prefix of `target` (or that names nothing) decides.
bool enabled_for(std::string_view target, Level level) {
    const std::shared_ptr<const Config> cfg = current_config();
    for (auto it = cfg->directives.rbegin(); it != cfg->directives.rend(); ++it) {
        if (it->name && target.compare(0, it->name->size(), *it->name) != 0) {
            continue;
        }
        return static_cast<int>(level) <= static_cast<int>(it->level);
    }
    return false;
}

/// Rust: `env_filter::Builder::insert_directive` -- a directive with the same
/// name replaces the old one in place, a new name is appended.
void insert_directive(State &s, Directive directive) {
    for (Directive &d : s.directives) {
        if (d.name == directive.name) {
            d = directive;
            return;
        }
    }
    s.directives.push_back(std::move(directive));
}

/// Rust: `log::LevelFilter::from_str` (names only, ASCII case-insensitive).
std::optional<Level> level_from_str(std::string_view text) {
    static constexpr std::pair<std::string_view, Level> kNames[] = {
        {"off", Level::Off},   {"error", Level::Error}, {"warn", Level::Warn},
        {"info", Level::Info}, {"debug", Level::Debug}, {"trace", Level::Trace},
    };
    for (const auto &[name, level] : kNames) {
        if (text.size() == name.size()) {
            bool same = true;
            for (size_t i = 0; i < text.size(); ++i) {
                char a = text[i];
                if (a >= 'A' && a <= 'Z') {
                    a = static_cast<char>(a - 'A' + 'a');
                }
                if (a != name[i]) {
                    same = false;
                    break;
                }
            }
            if (same) {
                return level;
            }
        }
    }
    return std::nullopt;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

/// Rust: `env_filter::parser::parse_spec`, minus the `/regex` message filter
/// (nothing in this project sets one; a spec carrying one is parsed up to the
/// '/' and the regex is ignored).  Measured against env_filter 1.0.0 with a
/// rustc probe: a spec with more than one '/' is rejected as a whole and no
/// directive from it is applied, a directive with more than one '=' is
/// rejected alone, and levels are names only (log 0.4.29's LevelFilter::from_str
/// rejects "4").
void parse_spec(std::string_view spec) {
    State &s = state();
    std::vector<Directive> parsed;
    std::vector<std::string> errors;

    const size_t first_slash = spec.find('/');
    const size_t second_slash = first_slash == std::string_view::npos
                                    ? std::string_view::npos
                                    : spec.find('/', first_slash + 1);
    if (second_slash != std::string_view::npos) {
        // Rust: `parse_spec` returns an empty ParseResult for this, so nothing
        // from the spec is applied.
        std::fprintf(stderr, "warning: invalid logging spec '%.*s' (too many '/'s), ignoring it\n",
                     static_cast<int>(spec.size()), spec.data());
        return;
    }
    std::string_view mods =
        first_slash == std::string_view::npos ? spec : spec.substr(0, first_slash);

    while (!mods.empty()) {
        const size_t comma = mods.find(',');
        const std::string_view part = trim(mods.substr(0, comma));
        mods.remove_prefix(comma == std::string_view::npos ? mods.size() : comma + 1);
        if (part.empty()) {
            continue;
        }
        const size_t eq = part.find('=');
        if (eq == std::string_view::npos) {
            if (std::optional<Level> level = level_from_str(part)) {
                parsed.push_back(Directive{std::nullopt, *level});
            } else {
                // A bare name is the module, at the maximum level.
                parsed.push_back(Directive{std::string(part), Level::Trace});
            }
            continue;
        }
        if (part.find('=', eq + 1) != std::string_view::npos) {
            errors.push_back("invalid logging spec '" + std::string(part) + "'");
            continue;
        }
        const std::string_view name = trim(part.substr(0, eq));
        const std::string_view value = trim(part.substr(eq + 1));
        if (value.empty()) {
            parsed.push_back(Directive{std::string(name), Level::Trace});
            continue;
        }
        if (std::optional<Level> level = level_from_str(value)) {
            parsed.push_back(Directive{std::string(name), *level});
        } else {
            errors.push_back("invalid logging spec '" + std::string(value) + "'");
        }
    }

    for (const std::string &error : errors) {
        // Rust: env_filter's `parse` warns and ignores the offending directive.
        std::fprintf(stderr, "warning: %s, ignoring it\n", error.c_str());
    }

    {
        std::lock_guard<std::mutex> guard(s.config_mutex);
        for (Directive &d : parsed) {
            insert_directive(s, std::move(d));
        }
    }
    rebuild();
}

/// Rust: env_logger's default format indents the lines of a multi-line message
/// after the first by 4 spaces (ConfigurableFormat::default, indent: Some(4)).
std::string indent_lines(std::string_view message) {
    std::string out;
    out.reserve(message.size());
    for (size_t i = 0; i < message.size(); ++i) {
        out.push_back(message[i]);
        if (message[i] == '\n') {
            out += "    ";
        }
    }
    return out;
}

void write_all(int fd, std::string_view data) {
    size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n <= 0) {
            return; // Rust's env_logger ignores write errors as well
        }
        done += static_cast<size_t>(n);
    }
}

/// The sink write_literal() uses. A plain atomic int rather than State::sink:
/// write_literal runs inside the handler of an allocation failure, so it must
/// not lock, must not touch state() (whose static initialisation allocates)
/// and must not format. main.cpp sets it through set_sink() before any thread
/// exists, so the relaxed read always sees the daemon's sink.
std::atomic<int> fallback_sink{STDERR_FILENO};

} // namespace

void set_sink(int fd) {
    State &s = state();
    std::lock_guard<std::mutex> guard(s.sink_mutex);
    s.sink = fd;
    fallback_sink.store(fd, std::memory_order_relaxed);
}

void set_format(Format format) {
    State &s = state();
    std::lock_guard<std::mutex> guard(s.sink_mutex);
    s.format = format;
}

Format format() {
    State &s = state();
    std::lock_guard<std::mutex> guard(s.sink_mutex);
    return s.format;
}

void set_level(Level level) {
    State &s = state();
    {
        std::lock_guard<std::mutex> guard(s.config_mutex);
        // Rust: `Builder::filter_level` = `filter(None, level)`.
        insert_directive(s, Directive{std::nullopt, level});
    }
    rebuild();
}

namespace {

/// The level any directive allows, as Rust's `log::max_level()`: one relaxed
/// load unless the filter has never been built (first use, or after
/// reset_for_test()), in which case current_config() builds it once.
int max_level() {
    State &s = state();
    int value = s.max_level.load(std::memory_order_relaxed);
    if (value == State::unbuilt) {
        (void)current_config();
        value = s.max_level.load(std::memory_order_relaxed);
    }
    return value;
}

} // namespace

Level level() { return static_cast<Level>(max_level()); }

bool enabled(Level level_value) {
    if (level_value == Level::Off) {
        return false;
    }
    // Cheap pre-check with the highest level any directive allows; the
    // per-target decision is made in write().
    return static_cast<int>(level_value) <= max_level();
}

std::string target_for_file(const char *file) {
    std::string_view path(file != nullptr ? file : "");
    // Drop everything before the last "src/", so an absolute __FILE__ gives the
    // same target as a relative one.
    const size_t src = path.rfind("src/");
    if (src != std::string_view::npos) {
        path.remove_prefix(src + 4);
    } else {
        while (!path.empty() && path.front() == '/') {
            path.remove_prefix(1);
        }
    }
    // Strip the extension.
    const size_t dot = path.rfind('.');
    if (dot != std::string_view::npos) {
        path = path.substr(0, dot);
    }
    std::string module;
    for (char c : path) {
        if (c == '/') {
            module += "::";
        } else {
            module += c;
        }
    }
    if (module.empty()) {
        return "fuse_overlayfs";
    }
    if (module == "main") {
        return "fuse_overlayfs"; // Rust: main.rs is the crate root module
    }
    // Rust has one module per .rs file; overlay.rs is split over several .cpp
    // files, and all of them log with the overlay target.
    if (module.rfind("overlay::", 0) == 0) {
        module = "overlay";
    }
    // src/fuse/fuse.cpp backs fuser, not a module of this crate.
    if (module.rfind("fuse::", 0) == 0) {
        module = "fuse";
    }
    return "fuse_overlayfs::" + module;
}

void parse_filter_spec(std::string_view spec) { parse_spec(spec); }

void parse_env_filter() {
    // Rust: `Builder::parse_default_env` = `parse_env(Env::default())`, whose
    // filter variable is RUST_LOG.
    if (const char *spec = std::getenv("RUST_LOG")) {
        parse_filter_spec(spec);
    }
}

void write(Level level_value, std::string_view target, std::string_view message) {
    if (level_value == Level::Off || !enabled_for(target, level_value)) {
        return;
    }
    State &s = state();
    std::lock_guard<std::mutex> guard(s.sink_mutex);
    const std::string line = format_record(level_value, target, message, s.format);
    write_all(s.sink, line);
}

void write_literal(Level level_value, std::string_view literal) noexcept {
    if (level_value == Level::Off) {
        return;
    }
    // write(2) on a literal: no lock, no allocation, no filter. The record
    // that could not be formatted is replaced, not lost silently.
    const int fd = fallback_sink.load(std::memory_order_relaxed);
    size_t done = 0;
    while (done < literal.size()) {
        const ssize_t n = ::write(fd, literal.data() + done, literal.size() - done);
        if (n <= 0) {
            return;
        }
        done += static_cast<size_t>(n);
    }
}

std::string_view level_name(Level level_value) {
    switch (level_value) {
    case Level::Error:
        return "ERROR";
    case Level::Warn:
        return "WARN ";
    case Level::Info:
        return "INFO ";
    case Level::Debug:
        return "DEBUG";
    case Level::Trace:
        return "TRACE";
    case Level::Off:
        break;
    }
    return "OFF  ";
}

std::string format_record(Level level_value, std::string_view target, std::string_view message,
                          Format format_value) {
    std::string line;
    if (format_value == Format::Prefix) {
        // main.rs:115-118: `writeln!(buf, "fuse-overlayfs: {}", record.args())`,
        // with no indentation applied to a multi-line message.
        line = "fuse-overlayfs: ";
        line += message;
        line += '\n';
        return line;
    }
    // env_logger's default format: "[<timestamp> <LEVEL padded to 5> <target>] <message>".
    line = '[';
    line += timestamp_seconds();
    line += ' ';
    line += level_name(level_value);
    line += ' ';
    line += target;
    line += "] ";
    line += indent_lines(message);
    line += '\n';
    return line;
}

std::string timestamp_seconds() {
    // env_logger prints `jiff::Timestamp` at precision 0: RFC 3339 in UTC,
    // seconds resolution, e.g. "2026-12-11T10:33:42Z".
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buf[32];
    const size_t n = std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf, n);
}

void reset_for_test() {
    State &s = state();
    {
        std::lock_guard<std::mutex> guard(s.config_mutex);
        s.directives.clear();
    }
    rebuild();
    std::lock_guard<std::mutex> guard(s.sink_mutex);
    s.sink = STDERR_FILENO;
    s.format = Format::Prefix;
    fallback_sink.store(STDERR_FILENO, std::memory_order_relaxed);
}

} // namespace ovl::log
