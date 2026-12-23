// SPDX-License-Identifier: GPL-2.0-or-later
//
// The two line formats main.rs configures, checked against what the oracle
// binary writes (probe in log.hpp: "FUSE_OVERLAYFS_DEBUG_LOG=... oracle
// -o lowerdir=/nonexistent-lower /nonexistent-mnt" produced
// "[2026-12-11T10:33:42Z WARN  fuse_overlayfs::direct] cannot resolve ...").

#include <format>
#include <new>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include <unistd.h>

#include "log.hpp"

namespace {

// Strips the RFC 3339 timestamp, which is the only part that varies.
std::string without_timestamp(const std::string &line) {
    const size_t close = line.find(' ');
    EXPECT_EQ(line.front(), '[');
    return line.substr(close);
}

} // namespace

TEST(Log, test_prefix_format_has_no_indent) {
    // main.rs:115-118: writeln!(buf, "fuse-overlayfs: {}", record.args()).
    EXPECT_EQ(ovl::log::format_record(ovl::log::Level::Warn, "fuse_overlayfs::layer", "short read",
                                      ovl::log::Format::Prefix),
              "fuse-overlayfs: short read\n");
    // A multi-line message keeps its newlines: the custom format applies no
    // indent (measured on the oracle: "fuse-overlayfs: a$  $  b$").
    EXPECT_EQ(ovl::log::format_record(ovl::log::Level::Error, "fuse_overlayfs", "a\n\nb",
                                      ovl::log::Format::Prefix),
              "fuse-overlayfs: a\n\nb\n");
}

TEST(Log, test_env_logger_format_prefix) {
    const std::string line =
        ovl::log::format_record(ovl::log::Level::Warn, "fuse_overlayfs::direct",
                                "cannot resolve path /x", ovl::log::Format::EnvLogger);
    // "[<RFC3339> WARN  fuse_overlayfs::direct] cannot resolve path /x\n"
    EXPECT_EQ(without_timestamp(line), " WARN  fuse_overlayfs::direct] cannot resolve path /x\n");
    // The timestamp is RFC 3339 UTC at second precision, 20 bytes long
    // ("YYYY-MM-DDTHH:MM:SSZ").
    ASSERT_EQ(line.front(), '[');
    const std::string ts = line.substr(1, 20); // the timestamp itself
    EXPECT_EQ(line[21], ' ');                  // then a single space before the level
    EXPECT_EQ(ts[4], '-');
    EXPECT_EQ(ts[7], '-');
    EXPECT_EQ(ts[10], 'T');
    EXPECT_EQ(ts[13], ':');
    EXPECT_EQ(ts[16], ':');
    EXPECT_EQ(ts[19], 'Z');
}

TEST(Log, test_env_logger_level_padding) {
    // {level:<5}: ERROR fills the field, the others are padded, so INFO/WARN
    // are followed by two spaces.
    const auto tail = [](ovl::log::Level level) {
        const std::string line =
            ovl::log::format_record(level, "fuse_overlayfs", "m", ovl::log::Format::EnvLogger);
        return without_timestamp(line);
    };
    EXPECT_EQ(tail(ovl::log::Level::Error), " ERROR fuse_overlayfs] m\n");
    EXPECT_EQ(tail(ovl::log::Level::Warn), " WARN  fuse_overlayfs] m\n");
    EXPECT_EQ(tail(ovl::log::Level::Info), " INFO  fuse_overlayfs] m\n");
    EXPECT_EQ(tail(ovl::log::Level::Debug), " DEBUG fuse_overlayfs] m\n");
    EXPECT_EQ(tail(ovl::log::Level::Trace), " TRACE fuse_overlayfs] m\n");
}

TEST(Log, test_env_logger_indents_continuation_lines) {
    // env_logger's default format indents every line after the first by 4
    // spaces, including an empty one ("multi$    line$    message$").
    const std::string line = ovl::log::format_record(ovl::log::Level::Debug, "fuse_overlayfs",
                                                     "multi\nline\n", ovl::log::Format::EnvLogger);
    EXPECT_EQ(without_timestamp(line), " DEBUG fuse_overlayfs] multi\n    line\n    \n");
}

TEST(Log, test_target_for_file) {
    // Rust module path per translation unit, so that a split overlay.rs keeps
    // one target.
    EXPECT_EQ(ovl::log::target_for_file("src/overlay.rs"), "fuse_overlayfs::overlay");
    EXPECT_EQ(ovl::log::target_for_file("/build/src/layer.cpp"), "fuse_overlayfs::layer");
    EXPECT_EQ(ovl::log::target_for_file("src/overlay/core.cpp"), "fuse_overlayfs::overlay");
    EXPECT_EQ(ovl::log::target_for_file("src/sys/io.cpp"), "fuse_overlayfs::sys::io");
    EXPECT_EQ(ovl::log::target_for_file("src/main.cpp"), "fuse_overlayfs");
}

TEST(Log, test_filter_directives) {
    // env_filter semantics: the longest directive name that is a prefix of the
    // target wins, a bare level is the global directive, and filter_level is
    // the nameless directive.
    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    ovl::log::parse_filter_spec("fuse_overlayfs::quota=info");
    EXPECT_TRUE(ovl::log::enabled(ovl::log::Level::Info));
    EXPECT_TRUE(ovl::log::enabled(ovl::log::Level::Warn));
    EXPECT_FALSE(ovl::log::enabled(ovl::log::Level::Debug));

    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Error);
    ovl::log::parse_filter_spec("off");
    EXPECT_FALSE(ovl::log::enabled(ovl::log::Level::Error));

    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    EXPECT_TRUE(ovl::log::enabled(ovl::log::Level::Warn));
    EXPECT_FALSE(ovl::log::enabled(ovl::log::Level::Info));
}

TEST(Log, test_filter_spec_invalid_forms) {
    // Measured against env_filter 1.0.0 with a rustc probe (see parse_spec):
    // a numeric level is not a level and not a module name either, a directive
    // with two '=' is rejected as a whole, and a spec with two '/' applies
    // nothing at all.
    // A bare "4" is not a level (log 0.4.29 rejects numerals) but IS a module
    // name at the maximum level, exactly as env_filter's parse_spec does.
    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    ovl::log::parse_filter_spec("4");
    EXPECT_EQ(ovl::log::level(), ovl::log::Level::Trace);

    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    ovl::log::parse_filter_spec("a=warn=info");
    EXPECT_EQ(ovl::log::level(), ovl::log::Level::Warn);

    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    ovl::log::parse_filter_spec("a=debug/b/c");
    EXPECT_EQ(ovl::log::level(), ovl::log::Level::Warn);
    EXPECT_FALSE(ovl::log::enabled(ovl::log::Level::Info));

    // A bad directive does not discard the good ones next to it.
    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    ovl::log::parse_filter_spec("a=bad,fuse_overlayfs::quota=info");
    EXPECT_EQ(ovl::log::level(), ovl::log::Level::Info);
    EXPECT_TRUE(ovl::log::enabled(ovl::log::Level::Info));

    // A bare name is the module at the maximum level.
    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    ovl::log::parse_filter_spec("fuse_overlayfs::quota");
    EXPECT_EQ(ovl::log::level(), ovl::log::Level::Trace);
    ovl::log::reset_for_test();
}

TEST(Log, test_write_filters_by_target) {
    // The per-target decision: with RUST_LOG=fuse_overlayfs::quota=info on top
    // of the Warn default, only quota's info records are written.
    int fds[2] = {-1, -1};
    ASSERT_EQ(::pipe(fds), 0);
    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Warn);
    ovl::log::set_format(ovl::log::Format::Prefix);
    ovl::log::set_sink(fds[1]);

    ovl::log::write(ovl::log::Level::Info, "fuse_overlayfs::quota", "hidden");
    ovl::log::write(ovl::log::Level::Warn, "fuse_overlayfs::quota", "shown");
    ovl::log::parse_filter_spec("fuse_overlayfs::quota=info");
    ovl::log::write(ovl::log::Level::Info, "fuse_overlayfs::quota", "now-shown");
    ovl::log::write(ovl::log::Level::Info, "fuse_overlayfs::layer", "still-hidden");

    ::close(fds[1]);
    std::string got;
    char buf[256];
    ssize_t n = 0;
    while ((n = ::read(fds[0], buf, sizeof(buf))) > 0) {
        got.append(buf, static_cast<size_t>(n));
    }
    ::close(fds[0]);
    EXPECT_EQ(got, "fuse-overlayfs: shown\nfuse-overlayfs: now-shown\n");
    ovl::log::reset_for_test();
}

// ---------------------------------------------------------------------------
// The logger never throws (log.hpp OVL_LOG_): every site that reports an
// allocation failure logs from inside its handler, so a std::format that runs
// out of memory must degrade the record, not replace the handler with
// std::terminate.
// ---------------------------------------------------------------------------

namespace {

// A type whose formatter throws, as std::format does when its own buffer
// cannot be allocated. Used through the real macro, so what is tested is the
// macro's handler and not a copy of it.
struct ThrowingValue {};

} // namespace

template <> struct std::formatter<ThrowingValue> {
    constexpr auto parse(std::format_parse_context &ctx) { return ctx.begin(); }
    // The return type is spelled out: the formatter must look like a formatter
    // (its result is format_context's iterator) for std::format to accept the
    // type at all, and this one never returns one.
    std::format_context::iterator format(const ThrowingValue &, std::format_context &) const {
        throw std::bad_alloc();
    }
};

TEST(Log, test_log_macro_does_not_throw_when_formatting_runs_out_of_memory) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(::pipe(fds), 0);
    ovl::log::reset_for_test();
    ovl::log::set_level(ovl::log::Level::Error);
    ovl::log::set_format(ovl::log::Format::Prefix);
    ovl::log::set_sink(fds[1]);

    EXPECT_NO_THROW(LOG_ERROR("value {}", ThrowingValue{}));

    ::close(fds[1]);
    std::string got;
    char buf[256];
    ssize_t n = 0;
    while ((n = ::read(fds[0], buf, sizeof(buf))) > 0) {
        got.append(buf, static_cast<size_t>(n));
    }
    ::close(fds[0]);
    // The record's text is replaced by the constant, not lost and not fatal.
    EXPECT_EQ(got, "fuse-overlayfs: log record dropped: out of memory\n");
    ovl::log::reset_for_test();
}

TEST(Log, test_write_literal_appends_without_formatting) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(::pipe(fds), 0);
    ovl::log::reset_for_test();
    ovl::log::set_sink(fds[1]);

    ovl::log::write_literal(ovl::log::Level::Error, "raw\n");
    // Level::Off and a disabled level: write_literal is the last resort of an
    // ENABLED record, but it still respects Off, which means "no records".
    ovl::log::write_literal(ovl::log::Level::Off, "off\n");

    ::close(fds[1]);
    std::string got;
    char buf[256];
    ssize_t n = 0;
    while ((n = ::read(fds[0], buf, sizeof(buf))) > 0) {
        got.append(buf, static_cast<size_t>(n));
    }
    ::close(fds[0]);
    EXPECT_EQ(got, "raw\n");
    ovl::log::reset_for_test();
}
