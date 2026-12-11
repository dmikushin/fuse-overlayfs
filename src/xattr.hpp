// SPDX-License-Identifier: GPL-2.0-or-later
//
// Xattr handling: namespace filtering, encoding/decoding, stat override, ACL
// inheritance.  Port of src/xattr.rs.

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "datasource.hpp"

namespace ovl::xattr {

// Internal xattr prefixes, hidden from userspace.
// C++: `&'static str` -> std::string_view, as in datasource.hpp.
inline constexpr std::string_view XATTR_PREFIX = "user.fuseoverlayfs.";
inline constexpr std::string_view OPAQUE_XATTR = "user.fuseoverlayfs.opaque";
inline constexpr std::string_view ORIGIN_XATTR = "user.fuseoverlayfs.origin";

inline constexpr std::string_view XATTR_CONTAINERS_OVERRIDE_PREFIX = "user.containers.override_";

inline constexpr std::string_view UNPRIVILEGED_XATTR_PREFIX = "user.overlay.";
inline constexpr std::string_view UNPRIVILEGED_OPAQUE_XATTR = "user.overlay.opaque";

inline constexpr std::string_view PRIVILEGED_XATTR_PREFIX = "trusted.overlay.";
inline constexpr std::string_view PRIVILEGED_OPAQUE_XATTR = "trusted.overlay.opaque";

inline constexpr std::string_view XATTR_SECURITY_PREFIX = "security.";

inline constexpr std::string_view OPAQUE_WHITEOUT = ".wh..wh..opq";

/// Check if a user can access (see) this xattr name.
/// Internal overlay xattrs are hidden.
bool can_access_xattr(std::string_view name, StatOverrideMode stat_override_mode);

/// Check if an xattr name is encoded with the containers override prefix.
bool is_encoded_xattr_name(std::string_view name, StatOverrideMode stat_override_mode);

/// Decode an xattr name: strip containers override prefix if encoded,
/// return the name if accessible, or None if internal.
std::optional<std::string_view> decode_xattr_name(std::string_view name,
                                                  StatOverrideMode stat_override_mode);

/// Encode an xattr name for storage: if the name is an internal xattr
/// and we're in containers mode, prefix it with the containers override prefix.
/// Returns None if the name cannot be stored.
std::optional<std::string> encode_xattr_name(std::string_view name,
                                             StatOverrideMode stat_override_mode);

/// Filter an xattr list buffer: remove internal xattrs that should be hidden,
/// decode encoded container xattr names.
/// Rust: `filter_xattr_list(buf: &[u8]) -> Vec<u8>` returns the filtered buffer
/// itself (its doc comment calls it "the new length" but the code returns the
/// Vec), so this returns those bytes, NUL-terminated entries included.
std::string filter_xattr_list(std::string_view buf, StatOverrideMode stat_override_mode);

} // namespace ovl::xattr
