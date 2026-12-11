// SPDX-License-Identifier: GPL-2.0-or-later
//
// UID/GID mapping: bidirectional translation between host and container IDs.
// Port of src/mapping.rs.

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ovl::mapping {

/// A single mapping entry: maps [host..host+len) <-> [to..to+len).
struct IdMapping {
    uint32_t host = 0;
    uint32_t to = 0;
    uint32_t len = 0;
};

/// Overflow UID and GID read from /proc/sys/kernel/overflow{u,g}id.
struct OverflowIds {
    uint32_t uid = 0;
    uint32_t gid = 0;

    static OverflowIds read();
};

/// Parse a mapping string like "0:1000:1:1:1001:1" into a list of IdMapping.
/// Format: colon-separated triples of host:to:len.
std::expected<std::vector<IdMapping>, std::string> parse_mappings(std::string_view s);

/// Look up an ID through the mapping table.
///
/// - `direct=true`: host->container (used when reading from disk to present to FUSE)
/// - `direct=false`: container->host (used when writing from FUSE to disk)
uint32_t find_mapping(uint32_t id, const std::vector<IdMapping> &mappings, bool direct,
                      bool squash_to_root, std::optional<uint32_t> squash_to_id,
                      uint32_t overflow_id);

}  // namespace ovl::mapping
