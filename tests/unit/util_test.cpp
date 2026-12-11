// SPDX-License-Identifier: GPL-2.0-or-later
//
// Byte-exact tests of the Rust-formatting helpers.  Every expected value below
// was produced by rustc on this machine (programs and corpora in
// ~/scratch/fuse-overlayfs/cpp-port/oracle-rust/), not written by hand: the
// wider sweeps are 2582080 cases for from_utf8_lossy, 2324175 for Debug on str
// and 1112597 for Debug on OsStr, all identical to Rust.

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "util.hpp"

namespace {

struct Case {
    std::string_view input;
    std::string_view want;
};

void expect_cases(const std::vector<Case> &cases, std::string (*fn)(std::string_view)) {
    for (const Case &c : cases) {
        EXPECT_EQ(fn(c.input), c.want) << "input bytes: " << testing::PrintToString(c.input);
    }
}

} // namespace

TEST(Util, test_from_utf8_lossy_matches_rust) {
    // Rust: String::from_utf8_lossy
    const std::vector<Case> cases{
        {"a\xFF", "a\xEF\xBF\xBD"},
        {"\xFF"
         "b",
         "\xEF\xBF\xBD"
         "b"},
        {"\xC3(", "\xEF\xBF\xBD("},
        // An overlong pair and a surrogate are invalid byte by byte, so each
        // byte gets its own U+FFFD, exactly as Rust's error_len decides.
        {"\xC0\xAF", "\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"\xED\xA0\x80", "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
        {"\xED\xBF\xBF", "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
        // A truncated sequence at the end of the input is one U+FFFD.
        {"\xE2\x82", "\xEF\xBF\xBD"},
        {"\xF0\x9F", "\xEF\xBF\xBD"},
        // Well-formed input is returned unchanged.
        {"\xE2\x82\xAC", "\xE2\x82\xAC"},
        {"\xF4\x8F\xBF\xBF", "\xF4\x8F\xBF\xBF"},
        {"\xF0\x90\x80\x80", "\xF0\x90\x80\x80"},
        {"", ""},
    };
    expect_cases(cases, ovl::from_utf8_lossy);
}

TEST(Util, test_is_valid_utf8) {
    EXPECT_TRUE(ovl::is_valid_utf8(""));
    EXPECT_TRUE(ovl::is_valid_utf8("plain"));
    EXPECT_TRUE(ovl::is_valid_utf8("\xE2\x82\xAC"));
    EXPECT_FALSE(ovl::is_valid_utf8("\xFF"));
    EXPECT_FALSE(ovl::is_valid_utf8("\xC3("));
    EXPECT_FALSE(ovl::is_valid_utf8("\xED\xA0\x80"));
    EXPECT_FALSE(ovl::is_valid_utf8("\xE2\x82"));
}

TEST(Util, test_rust_debug_str_matches_rust) {
    // Rust: {:?} on a &str / String
    const std::vector<Case> cases{
        {"a\xFF"
         "b",
         "\"a\xEF\xBF\xBD"
         "b\""},
        {"a\"b", "\"a\\\"b\""},
        {"a\\b", "\"a\\\\b\""},
        {std::string_view("\x00", 1), "\"\\0\""},
        {"\x1F", "\"\\u{1f}\""},
        {"\x7F", "\"\\u{7f}\""},
        {"\xC2\xA9", "\"\xC2\xA9\""},
        {"\xC2\x85", "\"\\u{85}\""},
        {"\xE2\x80\x8B", "\"\\u{200b}\""},
        {"\x01\x02", "\"\\u{1}\\u{2}\""},
        {"\x09\x0A\x0D", "\"\\t\\n\\r\""},
        {"plain/path.dat", "\"plain/path.dat\""},
        {"\xED\xA0\x80", "\"\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\""},
        {"", "\"\""},
    };
    expect_cases(cases, ovl::rust_debug);
}

TEST(Util, test_rust_debug_os_str_matches_rust) {
    // Rust: {:?} on an OsStr -- malformed bytes are one \xNN each, uppercase.
    const std::vector<Case> cases{
        {"\xFF", "\"\\xFF\""},
        {"\xC3(", "\"\\xC3(\""},
        {"\xED\xA0\x80", "\"\\xED\\xA0\\x80\""},
        {"\xF4\x90\x80\x80", "\"\\xF4\\x90\\x80\\x80\""},
        {"a\"b", "\"a\\\"b\""},
        {"a\xFF"
         "b",
         "\"a\\xFFb\""},
        {"\xC2\xA9", "\"\xC2\xA9\""},
        {std::string_view("\x00", 1), "\"\\0\""},
        {"\xC2\x85", "\"\\u{85}\""},
        {"\xE2\x80\x8B", "\"\\u{200b}\""},
        {"plain", "\"plain\""},
        {"a\\b", "\"a\\\\b\""},
    };
    expect_cases(cases, ovl::rust_debug_os_str);
}

TEST(Util, test_rust_debug_vec_and_option) {
    // Rust: {:?} on Vec<String> and Option<String>.
    EXPECT_EQ(ovl::rust_debug(std::vector<std::string>{}), "[]");
    EXPECT_EQ(ovl::rust_debug(std::vector<std::string>{"a", "b\n"}), "[\"a\", \"b\\n\"]");
    EXPECT_EQ(ovl::rust_debug(std::optional<std::string>{}), "None");
    EXPECT_EQ(ovl::rust_debug(std::optional<std::string>{"a"}), "Some(\"a\")");
    // The Dbg wrapper feeds the same text into a std::format string.
    EXPECT_EQ(std::format("{}", ovl::dbg(std::string_view("a\"b"))), "\"a\\\"b\"");
    EXPECT_EQ(std::format("{}", ovl::dbg_os(std::string_view("\xFF"))), "\"\\xFF\"");
}

TEST(Util, test_io_error_display_matches_rust) {
    // Rust: `io::Error::from_raw_os_error(n)` Display is
    // "<strerror(n)> (os error n)", where the text comes from strerror_r, i.e.
    // from the HOST libc. glibc says "Success" for errno 0 and "Operation not
    // supported" for 95; musl says "No error information" and "Not supported".
    // Both are what the Rust oracle prints on that libc, so the reference here
    // is this libc's strerror(), not a literal -- a literal would assert the
    // host instead of the port.
    for (const int e : {0, 2, 5, 13, 17, 22, 30, 95, 116, 200, 9999, -5}) {
        const std::string want =
            std::string(std::strerror(e)) + " (os error " + std::to_string(e) + ")";
        EXPECT_EQ(ovl::io_error_display(e), want) << "errno " << e;
    }

    // The suffix and the errno rendering are the port's own work, so they are
    // pinned without depending on any libc's text.
    EXPECT_TRUE(ovl::io_error_display(2).ends_with(" (os error 2)"));
    EXPECT_TRUE(ovl::io_error_display(9999).ends_with(" (os error 9999)"));
    EXPECT_TRUE(ovl::io_error_display(-5).ends_with(" (os error -5)"));

#if defined(__GLIBC__)
    // On glibc these were measured against a rustc binary built here; they are
    // checked only where the libc is glibc, since the texts are the libc's.
    EXPECT_EQ(ovl::io_error_display(0), "Success (os error 0)");
    EXPECT_EQ(ovl::io_error_display(2), "No such file or directory (os error 2)");
    EXPECT_EQ(ovl::io_error_display(17), "File exists (os error 17)");
    EXPECT_EQ(ovl::io_error_display(22), "Invalid argument (os error 22)");
    EXPECT_EQ(ovl::io_error_display(95), "Operation not supported (os error 95)");
    EXPECT_EQ(ovl::io_error_display(9999), "Unknown error 9999 (os error 9999)");
#endif
}

TEST(Util, test_rust_octal) {
    // rustc: format!("{:#o}", v)
    EXPECT_EQ(ovl::rust_octal(0), "0o0");
    EXPECT_EQ(ovl::rust_octal(0644), "0o644");
    EXPECT_EQ(ovl::rust_octal(0755), "0o755");
    EXPECT_EQ(ovl::rust_octal(0177777), "0o177777");
}

TEST(Util, test_next_multiple_of) {
    EXPECT_EQ(ovl::next_multiple_of(0, 4096), 0u);
    EXPECT_EQ(ovl::next_multiple_of(1, 4096), 4096u);
    EXPECT_EQ(ovl::next_multiple_of(4096, 4096), 4096u);
    EXPECT_EQ(ovl::next_multiple_of(4097, 4096), 8192u);
}
