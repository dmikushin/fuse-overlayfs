// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the logging setup of src/main.rs (env_logger 0.11.9 + log 0.4.29).
//
// main.rs has two configurations; both are reproduced here byte for byte:
//
// Measured on the oracle binary (04ca1ff), which is the ground truth for both
// configurations:
//   FUSE_OVERLAYFS_DEBUG_LOG=/.../probe.log oracle/fuse-overlayfs
//       -o lowerdir=/nonexistent-lower /nonexistent-mnt
//   -> "[2026-12-11T10:33:42Z WARN  fuse_overlayfs::direct] cannot resolve ..."
//      "[2026-12-11T10:33:42Z ERROR fuse_overlayfs] failed to load lower ..."
// i.e. the debug log DOES carry the env_logger default prefix (timestamp,
// 5-column level, module path), and main.rs:112-120's custom format is the
// "fuse-overlayfs: message" one.
//
// 1. FUSE_OVERLAYFS_DEBUG_LOG set: level Debug, env_logger default format with
//    the file as the sink:
//        [2026-12-01T10:11:12Z DEBUG fuse_overlayfs::layer] message
//    (level left-aligned in 5 columns, so INFO/WARN get two spaces; lines of a
//    multi-line message after the first are indented by 4 spaces; RUST_LOG is
//    NOT consulted in this configuration).
//
// 2. otherwise: level Debug with --debug and Warn without it, then RUST_LOG
//    overrides (main.rs `parse_default_env`), format `fuse-overlayfs: message`
//    on stderr, no indentation.
//
// Rust `{:?}` in a format string is spelled `{}` with the argument wrapped in
// ovl::dbg(...) (util.hpp); everything else is std::format syntax ({},
// {}, {:#x}, {:.3}, ...).  Arguments are evaluated only when the level is
// enabled, as in Rust.

#pragma once

#include <string>
#include <string_view>

#include "util.hpp"

namespace ovl::log {

/// Rust `log::Level` / `log::LevelFilter` (same order, Off below Error).
enum class Level : int { Off = 0, Error = 1, Warn = 2, Info = 3, Debug = 4, Trace = 5 };

/// Which line the sink receives.
enum class Format {
    /// main.rs custom format: `fuse-overlayfs: <message>`.
    Prefix,
    /// env_logger default format: `[<time> <LEVEL> <target>] <message>`.
    EnvLogger,
};

/// Where records go (a fd, usually 1 or 2 or a log file).  The caller keeps
/// ownership of the descriptor and must initialise before threads log.
void set_sink(int fd);
void set_format(Format format);
Format format();

/// `Builder::filter_level`.
void set_level(Level level);
Level level();

/// Rust `log_enabled!` -- the macro checks this before evaluating its
/// arguments, so a disabled record costs one relaxed load.
bool enabled(Level level);

/// Rust `module_path!()` of a C++ translation unit, the `target` field of a
/// record: "src/overlay/core.cpp" -> "fuse_overlayfs::overlay::core".  The
/// split of overlay.rs over src/overlay/*.cpp keeps the one Rust module name.
std::string target_for_file(const char *file);

/// `Builder::parse_filters`: RUST_LOG directives ("debug", "warn", "off",
/// "fuse_overlayfs::quota=info", comma separated).  env_filter semantics: the
/// longest directive name that is a prefix of the target wins.
void parse_filter_spec(std::string_view spec);

/// `Builder::parse_default_env`: parse_filter_spec(getenv("RUST_LOG")) when the
/// variable is set.
void parse_env_filter();

/// Append one formatted record to the sink.
void write(Level level, std::string_view target, std::string_view message);

/// Level as log prints it, left-aligned in 5 columns: "ERROR", "WARN ", "INFO ",
/// "DEBUG", "TRACE".
std::string_view level_name(Level level);

/// The record text as write() would append it, without touching the sink (for
/// the unit tests that check the format against env_logger's).
std::string format_record(Level level, std::string_view target, std::string_view message,
                          Format format);

/// `[Rfc3339 seconds]` of the current UTC time, e.g. "2026-12-01T10:11:12Z"
/// (jiff's Display of a Timestamp at precision 0, as env_logger prints it).
std::string timestamp_seconds();

/// Test/initialisation helper: forget the filter directives and the sink.
void reset_for_test();

/// Put LITERAL on the sink without touching the allocator, the filter or a
/// lock: the last resort of OVL_LOG_ when the record's own formatting ran out
/// of memory (see the macro below). A record that cannot be formatted is
/// replaced by LITERAL, so an out-of-memory failure stays visible instead of
/// turning into a std::terminate from inside a log call (measured: the 16 MiB
/// receive buffer's bad_alloc escaped through a LOG_ERROR in a worker's catch
/// block and aborted the daemon). No-op for Level::Off.
void write_literal(Level level, std::string_view literal) noexcept;

} // namespace ovl::log

// Logging never throws. `std::format` (and the record's own std::string)
// allocates, and every site that reports an allocation failure logs from
// inside its handler: a logger that can throw would replace that handler with
// std::terminate exactly when memory is short. The catch writes a constant
// instead (::ovl::log::write_literal allocates nothing), so the record is
// degraded, never fatal. The static target string may itself fail to
// initialize on the first record and is retried on the next.
#define OVL_LOG_(level_, ...)                                                                      \
    do {                                                                                           \
        try {                                                                                      \
            if (::ovl::log::enabled(level_)) {                                                     \
                static const ::std::string ovl_log_target_ =                                       \
                    ::ovl::log::target_for_file(__FILE__);                                         \
                ::ovl::log::write(level_, ovl_log_target_, ::std::format(__VA_ARGS__));            \
            }                                                                                      \
        } catch (...) {                                                                            \
            ::ovl::log::write_literal(level_,                                                      \
                                      "fuse-overlayfs: log record dropped: out of memory\n");      \
        }                                                                                          \
    } while (0)

#define LOG_ERROR(...) OVL_LOG_(::ovl::log::Level::Error, __VA_ARGS__)
#define LOG_WARN(...) OVL_LOG_(::ovl::log::Level::Warn, __VA_ARGS__)
#define LOG_INFO(...) OVL_LOG_(::ovl::log::Level::Info, __VA_ARGS__)
#define LOG_DEBUG(...) OVL_LOG_(::ovl::log::Level::Debug, __VA_ARGS__)
#define LOG_TRACE(...) OVL_LOG_(::ovl::log::Level::Trace, __VA_ARGS__)
