// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: open_flags.rs -- how a file is opened: the access mode of the raw open(2) flags.

#ifndef OVL_FUSE_LL_OPEN_FLAGS_HPP
#define OVL_FUSE_LL_OPEN_FLAGS_HPP

#include <cstdint>

namespace ovl::fuse::ll {

// fuser: #[repr(i32)] pub enum OpenAccMode { O_RDONLY, O_WRONLY, O_RDWR }. C++ deviation: the
// enumerators carry a trailing underscore, because <fcntl.h> defines O_RDONLY and friends as
// macros.
enum class OpenAccMode { O_RDONLY_ = 0, O_WRONLY_ = 1, O_RDWR_ = 2 };

// fuser: pub struct OpenFlags(pub i32): the raw open(2) flags of a request.
// `flags.0` in Rust reads `.v` in C++ (or use the implicit int conversion).
struct OpenFlags {
    int32_t v = 0;
    constexpr OpenFlags() = default;
    constexpr OpenFlags(int32_t value) : v(value) {}
    constexpr operator int32_t() const { return v; }
    constexpr OpenAccMode acc_mode() const {
        // O_ACCMODE is 3 on every Linux architecture.
        switch (v & 3) {
        case 1:
            return OpenAccMode::O_WRONLY_;
        case 2:
            return OpenAccMode::O_RDWR_;
        default:
            return OpenAccMode::O_RDONLY_;
        }
    }
    friend constexpr bool operator==(OpenFlags a, OpenFlags b) { return a.v == b.v; }
};

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_OPEN_FLAGS_HPP
