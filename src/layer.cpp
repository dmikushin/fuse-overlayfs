// SPDX-License-Identifier: GPL-2.0-or-later
//
// Layer management: represents a single overlay layer (lower or upper).
// Port of src/layer.rs.

#include "layer.hpp"

#include <format>
#include <memory>
#include <string>
#include <utility>

#include "config.hpp"
#include "direct.hpp"
#include "log.hpp"

namespace ovl {

OvlLayer OvlLayer::from_datasource(std::unique_ptr<DataSource> ds, bool low) {
    OvlLayer layer;
    layer.ds = std::move(ds);
    layer.low = low;
    return layer;
}

int OvlLayer::root_fd() const { return ds->root_fd(); }

dev_t OvlLayer::st_dev() const { return ds->st_dev(); }

StatOverrideMode OvlLayer::stat_override_mode() const { return ds->stat_override_mode(); }

namespace layer {

std::expected<std::vector<OvlLayer>, std::string> init_layers(
    std::string_view lowerdir, std::optional<std::string_view> upperdir,
    int nfs_filehandles_config, int xattr_permissions) {
    std::vector<OvlLayer> layers;
    // C++: config's functions live directly in namespace ovl (config.rs is a
    // module, its helpers are free functions), so Rust's `config::parse_lowerdir`
    // is spelled unqualified here.
    const std::vector<std::string> dirs = parse_lowerdir(lowerdir);

    // Upper layer first (if present)
    if (upperdir) {
        auto ds = std::make_unique<DirectAccess>();
        if (auto loaded = ds->load_data_source(*upperdir); !loaded) {
            return std::unexpected(std::format("failed to load upper layer {}: {}", *upperdir,
                                               loaded.error().to_string()));
        }

        // Apply xattr_permissions config to set stat override mode
        if (ds->stat_override_mode() == StatOverrideMode::None) {
            switch (xattr_permissions) {
                case 1:
                    ds->set_stat_override(StatOverrideMode::Privileged);
                    break;
                case 2:
                    ds->set_stat_override(StatOverrideMode::Containers);
                    break;
                default:
                    break;
            }
        }

        // Check NFS file handle requirements
        if (nfs_filehandles_config == 2 && ds->nfs_filehandles() != 1) {
            return std::unexpected(
                std::string("xino=on requires NFS file handle support on all layers"));
        }

        layers.push_back(OvlLayer::from_datasource(std::move(ds), false));
    }

    // Lower layers
    for (const std::string &dir : dirs) {
        const auto plugin = parse_plugin_path(dir);
        if (plugin.has_value()) {
            LOG_WARN("plugin layers not yet implemented: {}", dir);
            continue;
        }

        auto ds = std::make_unique<DirectAccess>();
        if (auto loaded = ds->load_data_source(dir); !loaded) {
            return std::unexpected(std::format("failed to load lower layer {}: {}", dir,
                                               loaded.error().to_string()));
        }

        if (nfs_filehandles_config == 2 && ds->nfs_filehandles() != 1) {
            return std::unexpected(
                std::format("xino=on requires NFS file handle support on layer {}", dir));
        }

        layers.push_back(OvlLayer::from_datasource(std::move(ds), true));
    }

    if (layers.empty()) {
        return std::unexpected(std::string("no layers specified"));
    }

    return layers;
}

bool all_same_device(const std::vector<OvlLayer> &layers) {
    if (layers.empty()) {
        return true;
    }
    const dev_t dev = layers[0].st_dev();
    for (const OvlLayer &layer : layers) {
        if (layer.st_dev() != dev) {
            return false;
        }
    }
    return true;
}

}  // namespace layer

}  // namespace ovl
