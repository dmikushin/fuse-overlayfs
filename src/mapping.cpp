// SPDX-License-Identifier: GPL-2.0-or-later
//
// UID/GID mapping: bidirectional translation between host and container IDs.
// Port of src/mapping.rs.

#include "mapping.hpp"

#include <charconv>
#include <format>
#include <fstream>
#include <limits>
#include <optional>

namespace ovl::mapping {
namespace {

/// Rust: `u32::from_str` -- an optional '+', then one or more ASCII digits, and
/// nothing else (no whitespace, no sign, no overflow).
std::optional<uint32_t> parse_u32(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    if (s.front() == '+') {
        s.remove_prefix(1);
        if (s.empty()) {
            return std::nullopt;
        }
    }
    uint64_t value = 0;
    for (char c : s) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<uint64_t>(c - '0');
        if (value > std::numeric_limits<uint32_t>::max()) {
            return std::nullopt;
        }
    }
    return static_cast<uint32_t>(value);
}

/// Rust: `read_proc_id` -- the trimmed contents of `path` as a u32.
std::optional<uint32_t> read_proc_id(std::string_view path) {
    std::ifstream file{std::string(path)};
    if (!file) {
        return std::nullopt;
    }
    // Rust: `fs::read_to_string` reads the whole file, then `trim()`.
    std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (file.bad()) {
        return std::nullopt;
    }
    // Rust: `s.trim().parse().ok()`, trim being Unicode whitespace; the files
    // read here only ever end in a newline.
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return std::nullopt;
    }
    const size_t end = text.find_last_not_of(" \t\r\n");
    return parse_u32(std::string_view(text).substr(begin, end - begin + 1));
}

} // namespace

OverflowIds OverflowIds::read() {
    OverflowIds ids;
    ids.uid = read_proc_id("/proc/sys/kernel/overflowuid").value_or(65534);
    ids.gid = read_proc_id("/proc/sys/kernel/overflowgid").value_or(65534);
    return ids;
}

std::expected<std::vector<IdMapping>, std::string> parse_mappings(std::string_view s) {
    // Rust echoes the whole input string in every error message.
    const std::string spec(s);
    // Rust: `format!("invalid mapping specified: {}", s)`.
    const auto invalid = [&spec]() {
        return std::unexpected(std::format("invalid mapping specified: {}", spec));
    };

    // Rust: `s.split(':').filter(|p| !p.is_empty())`.
    std::vector<std::string_view> parts;
    while (!s.empty()) {
        const size_t colon = s.find(':');
        const std::string_view part = s.substr(0, colon);
        if (!part.empty()) {
            parts.push_back(part);
        }
        if (colon == std::string_view::npos) {
            break;
        }
        s.remove_prefix(colon + 1);
    }
    if (parts.size() % 3 != 0) {
        return invalid();
    }

    std::vector<IdMapping> mappings;
    for (size_t i = 0; i < parts.size(); i += 3) {
        const std::optional<uint32_t> host = parse_u32(parts[i]);
        const std::optional<uint32_t> to = parse_u32(parts[i + 1]);
        const std::optional<uint32_t> len = parse_u32(parts[i + 2]);
        if (!host || !to || !len) {
            return invalid();
        }
        mappings.push_back(IdMapping{*host, *to, *len});
    }
    return mappings;
}

uint32_t find_mapping(uint32_t id, const std::vector<IdMapping> &mappings, bool direct,
                      bool squash_to_root, std::optional<uint32_t> squash_to_id,
                      uint32_t overflow_id) {
    // squash_to_uid/gid takes precedence over squash_to_root
    if (direct) {
        if (squash_to_id) {
            return *squash_to_id;
        }
        if (squash_to_root) {
            return 0;
        }
    }

    if (mappings.empty()) {
        return id;
    }

    for (const IdMapping &m : mappings) {
        if (direct) {
            if (id >= m.host && id - m.host < m.len) {
                // C++: unsigned arithmetic wraps exactly as Rust's release build
                // does (the release profile enables no overflow checks).
                return m.to + (id - m.host);
            }
        } else if (id >= m.to && id - m.to < m.len) {
            return m.host + (id - m.to);
        }
    }

    return overflow_id;
}

} // namespace ovl::mapping
