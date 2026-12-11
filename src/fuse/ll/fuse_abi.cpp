// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: impl fuse_setattr_in (ll/fuse_abi.rs 336-344).

#include "fuse/ll/fuse_abi.hpp"

#include "fuse/ll/flags.hpp"

namespace ovl::fuse::ll {

// fuser: fn atime_now(&self) -> bool: FattrFlags::from_bits_retain(self.valid)
// .contains(FattrFlags::FATTR_ATIME_NOW)
bool fuse_setattr_in_atime_now(const fuse_setattr_in &self) noexcept {
    return FattrFlags::from_bits_retain(self.valid).contains(FattrFlags::FATTR_ATIME_NOW);
}

// fuser: fn mtime_now(&self) -> bool: FattrFlags::from_bits_retain(self.valid)
// .contains(FattrFlags::FATTR_MTIME_NOW)
bool fuse_setattr_in_mtime_now(const fuse_setattr_in &self) noexcept {
    return FattrFlags::from_bits_retain(self.valid).contains(FattrFlags::FATTR_MTIME_NOW);
}

} // namespace ovl::fuse::ll
