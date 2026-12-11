// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/mod.rs, `mod test` (ll/mod.rs 293-323): the helpers its tests
// use. Shared by the ll layer's own tests (fuse_ll_reply_test.cpp,
// fuse_ll_notify_test.cpp, fuse_ll_request_test.cpp).
//
//   AlignedData<T>        fuser gets an 8-byte-aligned &[u8] so that its bytes
//                         can be cast to the C struct types; the encoders here
//                         copy their structs onto the wire instead, so the
//                         wrapper is not needed and is left out.
//   ioslice_to_vec        the byte stream a slice list flattens to; the wire.

#ifndef OVL_FUSE_LL_TEST_UTIL_HPP
#define OVL_FUSE_LL_TEST_UTIL_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <sys/uio.h>

namespace ovl::fuse::ll::test {

// fuser: pub(crate) fn ioslice_to_vec(s: &[IoSlice<'_>]) -> Vec<u8>
inline std::vector<uint8_t> ioslice_to_vec(std::span<const struct iovec> s) {
    size_t total = 0;
    for (const struct iovec &slice : s) {
        total += slice.iov_len;
    }
    std::vector<uint8_t> v;
    v.reserve(total);
    for (const struct iovec &slice : s) {
        const uint8_t *begin = static_cast<const uint8_t *>(slice.iov_base);
        v.insert(v.end(), begin, begin + slice.iov_len);
    }
    return v;
}

} // namespace ovl::fuse::ll::test

#endif // OVL_FUSE_LL_TEST_UTIL_HPP
