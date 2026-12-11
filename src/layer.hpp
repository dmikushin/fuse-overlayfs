// SPDX-License-Identifier: GPL-2.0-or-later
//
// Layer management: represents a single overlay layer (lower or upper).
// Port of src/layer.rs.

#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

#include "datasource.hpp"
#include "error.hpp"

namespace ovl {

/// A single overlay layer.
struct OvlLayer {
    /// The data source providing filesystem access for this layer.
    std::unique_ptr<DataSource> ds;

    /// Whether this is a lower (read-only) layer.
    bool low = false;

    /// Rust: `OvlLayer::from_datasource`.
    static OvlLayer from_datasource(std::unique_ptr<DataSource> ds, bool low);

    int root_fd() const;
    dev_t st_dev() const;
    StatOverrideMode stat_override_mode() const;
};

// Rust: `layer::init_layers` and `layer::all_same_device` are called with the
// module path, so they live in ovl::layer; the type they build, OvlLayer, is
// used unqualified by copyup and stays in ovl.
namespace layer {

/// Initialize layers from the parsed configuration.
/// Returns the vector of all layers, the upper one (when present) first.
// C++: Rust returns `Result<Vec<OvlLayer>, String>`; the error is a message
// main prints as `fuse-overlayfs: <message>`, so it stays a std::string.
std::expected<std::vector<OvlLayer>, std::string>
init_layers(std::string_view lowerdir, std::optional<std::string_view> upperdir,
            int nfs_filehandles_config, int xattr_permissions);

/// Check if all layers share the same device, enabling inode passthrough.
bool all_same_device(const std::vector<OvlLayer> &layers);

} // namespace layer

} // namespace ovl
