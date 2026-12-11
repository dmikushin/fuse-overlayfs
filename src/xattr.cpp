// SPDX-License-Identifier: GPL-2.0-or-later
//
// Xattr handling: namespace filtering, encoding/decoding, stat override, ACL
// inheritance.  Port of src/xattr.rs.

#include "xattr.hpp"

#include "util.hpp"

namespace ovl::xattr {

bool can_access_xattr(std::string_view name, StatOverrideMode stat_override_mode) {
    if (name.starts_with(XATTR_PREFIX)) {
        return false;
    }
    if (name.starts_with(PRIVILEGED_XATTR_PREFIX)) {
        return false;
    }
    if (name.starts_with(UNPRIVILEGED_XATTR_PREFIX)) {
        return false;
    }
    if (stat_override_mode == StatOverrideMode::Containers &&
        name.starts_with(XATTR_SECURITY_PREFIX)) {
        return false;
    }
    return true;
}

bool is_encoded_xattr_name(std::string_view name, StatOverrideMode stat_override_mode) {
    if (!name.starts_with(XATTR_CONTAINERS_OVERRIDE_PREFIX)) {
        return false;
    }
    const std::string_view inner = name.substr(XATTR_CONTAINERS_OVERRIDE_PREFIX.size());
    return !can_access_xattr(inner, stat_override_mode);
}

std::optional<std::string_view> decode_xattr_name(std::string_view name,
                                                  StatOverrideMode stat_override_mode) {
    if (is_encoded_xattr_name(name, stat_override_mode)) {
        return name.substr(XATTR_CONTAINERS_OVERRIDE_PREFIX.size());
    }
    if (can_access_xattr(name, stat_override_mode)) {
        return name;
    }
    return std::nullopt;
}

std::optional<std::string> encode_xattr_name(std::string_view name,
                                             StatOverrideMode stat_override_mode) {
    if (can_access_xattr(name, stat_override_mode)) {
        return std::string(name);
    }

    if (stat_override_mode != StatOverrideMode::Containers) {
        return std::nullopt;
    }

    // xattr name max is 255 bytes
    if (name.size() + XATTR_CONTAINERS_OVERRIDE_PREFIX.size() > 255) {
        return std::nullopt;
    }

    std::string encoded(XATTR_CONTAINERS_OVERRIDE_PREFIX);
    encoded += name;
    return encoded;
}

std::string filter_xattr_list(std::string_view buf, StatOverrideMode stat_override_mode) {
    std::string result;

    // xattr list is null-separated names
    size_t i = 0;
    while (i <= buf.size()) {
        const size_t nul = buf.find('\0', i);
        const std::string_view name_bytes =
            buf.substr(i, nul == std::string_view::npos ? buf.size() - i : nul - i);
        if (nul == std::string_view::npos) {
            i = buf.size() + 1;
        } else {
            i = nul + 1;
        }
        if (name_bytes.empty()) {
            continue;
        }
        // Rust: a name that is not valid UTF-8 is skipped (`from_utf8` Err).
        if (!is_valid_utf8(name_bytes)) {
            continue;
        }

        if (const std::optional<std::string_view> decoded =
                decode_xattr_name(name_bytes, stat_override_mode)) {
            result.append(*decoded);
            result.push_back('\0');
        }
    }

    return result;
}

} // namespace ovl::xattr
