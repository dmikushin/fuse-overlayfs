// SPDX-License-Identifier: GPL-2.0-or-later
//
// Copy-up logic: copies files from lower layers to the upper layer
// so that modifications can be applied.

#pragma once

#include <cerrno>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "error.hpp"
#include "layer.hpp"
#include "node.hpp"

namespace ovl {

/// How many taken workdir numbers `claim_wd_name` skips before giving up.
inline constexpr uint32_t WD_CLAIM_ATTEMPTS = 4096;

// C++: Rust returns `(String, CString, T)`. T is `()` for the makers that
// yield nothing (mkdirat, mknodat, symlinkat, renameat2), so the C++ claim
// has two shapes: with a value and without one.
template <class T> struct WdClaim {
    std::string name;
    std::string c_name;
    T value;
};

template <> struct WdClaim<void> {
    std::string name;
    std::string c_name;
};

/// Claim a fresh workdir entry: `make` creates (or renames into) the entry
/// named by the counter and must fail with EEXIST rather than replace or
/// reuse an existing one (mkdirat, mknodat, symlinkat, O_CREAT|O_EXCL,
/// renameat2(RENAME_NOREPLACE)).  On EEXIST the next number is tried, so an
/// entry already in the workdir -- left by an earlier mount or put there by
/// anyone else -- is never replaced, truncated or moved away.
// C++: the maker takes the name as a std::string_view; its bytes are exactly
// the C string the Rust code passed (CString::new on the decimal counter
// cannot fail, so the Rust EINVAL branch of this function is unreachable).
// Call as `claim_wd_name<void>(...)` or `claim_wd_name<sys::SafeFd>(...)`.
template <class T, class Make>
std::expected<WdClaim<T>, FsError> claim_wd_name(uint64_t &wd_counter, Make make) {
    for (uint32_t attempt = 0; attempt < WD_CLAIM_ATTEMPTS; ++attempt) {
        const std::string name = std::to_string(wd_counter);
        wd_counter += 1;
        auto made = make(std::string_view(name));
        if (made) {
            if constexpr (std::is_void_v<T>) {
                return WdClaim<void>{name, name};
            } else {
                return WdClaim<T>{name, name, std::move(*made)};
            }
        }
        if (made.error() == FsError(EEXIST)) {
            continue;
        }
        return std::unexpected(made.error());
    }
    return std::unexpected(FsError(EEXIST));
}

/// Create parent directories on the upper layer for a node that needs copy-up.
/// Recursively walks up the parent chain.
std::expected<void, FsError> create_node_directory(const std::vector<OvlLayer> &layers,
                                                   NodeArena &nodes, NodeId node_id, int workdir_fd,
                                                   uint64_t &wd_counter);

/// Copy a file from a lower layer to the upper layer.
/// After this call, node's layer_idx will be 0 (upper).
///
/// With `sync`, a regular file's data is flushed with fsync(2) before it is renamed
/// into place, like kernel overlayfs's default `fsync=auto`: otherwise a crash can
/// leave an empty or partial upper file that hides the intact lower one.
std::expected<void, FsError> copyup(const std::vector<OvlLayer> &layers, NodeArena &nodes,
                                    NodeId node_id, int workdir_fd, uint64_t &wd_counter,
                                    bool sync);

} // namespace ovl
