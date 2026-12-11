// SPDX-License-Identifier: GPL-2.0-or-later
//
// Formatting helpers that must reproduce Rust output byte for byte.

#pragma once

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ovl {

/// Rust: `String::from_utf8_lossy`.  Each maximal invalid subsequence becomes
/// one U+FFFD, exactly as Rust's Utf8Error::error_len decides it (an incomplete
/// sequence at the end of the input is one U+FFFD for the whole tail).
std::string from_utf8_lossy(std::string_view bytes);

/// Rust: `std::str::from_utf8(bytes).is_ok()`, i.e. is `bytes` well-formed UTF-8.
bool is_valid_utf8(std::string_view bytes);

/// Rust: `{:?}` on a `&str` / `String` / `OsStr`: double quotes, escapes from
/// char::escape_debug (\\ \" \n \r \t, \u{..} for other non-printable and for
/// grapheme-extending code points, printable text literal).
std::string rust_debug(std::string_view s);
std::string rust_debug(const std::string &s);

/// Rust: `{:?}` on an `OsStr` / `OsString`, which is NOT `{:?}` on a `&str`:
/// valid UTF-8 is escaped by char::escape_debug as usual, but every byte that
/// is not part of a well-formed sequence is printed as `\\xNN` with UPPERCASE
/// hex, one escape per byte (`0xED 0xA0 0x80` -> `\\xED\\xA0\\x80`), where the
/// str form would emit one U+FFFD for the whole malformed subsequence.
/// Measured against rustc: see oracle-rust/osstr_corpus.txt.
std::string rust_debug_os_str(std::string_view bytes);

/// Rust: `{:?}` on a `Vec<String>` / `Vec<&str>`: `["a", "b"]`, `[]` when empty.
std::string rust_debug(const std::vector<std::string> &v);
std::string rust_debug(const std::vector<std::string_view> &v);

/// Rust: `{:?}` on an `Option<String>`: `Some("a")` / `None`.
std::string rust_debug(const std::optional<std::string> &v);
std::string rust_debug(const std::optional<std::string_view> &v);

/// A value already rendered the way Rust `{:?}` renders it, so a Rust format
/// string can be copied with `{:?}` turned into `{}` and the argument wrapped:
///     Rust: debug!("unlink(parent={}, name={:?})", parent, lossy)
///     C++:  LOG_DEBUG("unlink(parent={}, name={})", parent, ovl::dbg(lossy));
class Dbg {
public:
    explicit Dbg(std::string rendered) : text_(std::move(rendered)) {}

    std::string_view text() const { return text_; }

private:
    std::string text_;
};

Dbg dbg(std::string_view s);
Dbg dbg(const std::string &s);
Dbg dbg(const std::vector<std::string> &v);
Dbg dbg(const std::vector<std::string_view> &v);
Dbg dbg(const std::optional<std::string> &v);
/// Rust `{:?}` on an `OsStr`; see rust_debug_os_str.
Dbg dbg_os(std::string_view bytes);

/// Rust: `u64::next_multiple_of` (0 stays 0).  `mult` must not be 0; Rust
/// panics there, this returns `value`.
uint64_t next_multiple_of(uint64_t value, uint64_t mult);

/// Rust: `io::Error::from_raw_os_error(errno)` Display text:
/// "No such file or directory (os error 2)".
std::string io_error_display(int errno_value);

/// Rust: `format!("{:#o}", v)`: "0o644", and "0o0" for zero.  (std::format's
/// `{:#o}` prints a leading "0" instead, which is a different string.)
std::string rust_octal(uint32_t v);

}  // namespace ovl

template <>
struct std::formatter<ovl::Dbg, char> {
    constexpr auto parse(std::format_parse_context &ctx) {
        auto it = ctx.begin();
        if (it != ctx.end() && *it == '?') {
            ++it;  // Rust `{:?}`: the value is already Debug-rendered
        }
        if (it != ctx.end() && *it != '}') {
            throw std::format_error("invalid format specifier for ovl::Dbg");
        }
        return it;
    }

    auto format(const ovl::Dbg &value, std::format_context &ctx) const {
        return std::ranges::copy(value.text(), ctx.out()).out;
    }
};
