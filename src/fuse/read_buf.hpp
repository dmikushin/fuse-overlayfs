// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 read_buf.rs.
//
// "A buffer that provides an aligned sub-slice for FUSE operations. This struct
// wraps a `Vec<u8>` and provides access to an aligned portion of the buffer,
// ensuring proper alignment for `fuse_in_header`."
//
// C++ deviation: Rust reuses the vector allocation through `&mut [u8]`; here
// the aligned slice is handed out as a std::span, the same (pointer, length)
// pair the caller needs for read(2) and for the request parsers.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "fuse/ll/fuse_abi.hpp"
#include "sys/fuse_dev.hpp"

namespace ovl::fuse {

// read_buf.rs 7-8: "Since the kernel may send up to `MAX_WRITE_SIZE` bytes in
// a write request, we use that value plus some extra space."
inline constexpr size_t FUSE_READ_BUF_SIZE = ::ovl::sys::MAX_WRITE_SIZE + 4096;

// fuser read_buf.rs 15-18: `pub(crate) struct FuseReadBuf { buffer: Vec<u8> }`.
class FuseReadBuf {
public:
    // fuser: FuseReadBuf::new(): `vec![0; BUFFER_SIZE]`. "The actual buffer may
    // be slightly larger to accommodate alignment requirements." — the storage
    // holds FUSE_READ_BUF_SIZE bytes and as_mut() gives up to `align - 1` of
    // them to alignment, exactly as the Rust slice split does.
    //
    // The allocator is jemalloc (third_party/jemalloc, linked into the daemon
    // and the tests: CMakeLists.txt), and that is what makes 16 MiB an ordinary
    // allocation: glibc served it with a fresh thread arena, a 64 MiB heap and
    // an mprotect of 16.6 MiB per buffer, 400-500 us on the pool loop
    // (~/scratch/fuse-overlayfs/fuser-port/reports/perf.md section 1).
    //
    // Uninitialized, and not `vec![0; n]`: nothing here reads a byte before
    // read(2) has filled it, and zeroing is measured to be the whole cost --
    // 32 workers in the daemon's pool shape, jemalloc, pool_done_us 3099/5445/
    // 4255 for make_unique_for_overwrite against 29577/27914/30217 for the
    // zeroed form and 30114/26904/25742 for std::vector<uint8_t>(n, 0)
    // (~/scratch/fuse-overlayfs/jemalloc/mb/alloc16.cpp, 3 runs each). The
    // Rust vec![0; n] gets its zeroes from the kernel's fresh pages; jemalloc
    // does not promise that, so the zeroed spelling really does memset 16 MiB
    // per worker.
    FuseReadBuf() : buffer_(std::make_unique_for_overwrite<uint8_t[]>(FUSE_READ_BUF_SIZE)) {}

    // A request buffer is up to 16 MiB + 4 KiB, one per loop thread for the
    // life of the session: copying it would be pointless and expensive.
    FuseReadBuf(const FuseReadBuf &) = delete;
    FuseReadBuf &operator=(const FuseReadBuf &) = delete;
    FuseReadBuf(FuseReadBuf &&) = default;
    FuseReadBuf &operator=(FuseReadBuf &&) = default;

    // fuser: FuseReadBuf::as_mut() -> &mut [u8]:
    //
    //     let alignment = align_of::<abi::fuse_in_header>();
    //     let off = alignment - (self.buffer.as_ptr() as usize) % alignment;
    //     if off == alignment { &mut self.buffer } else { &mut self.buffer[off..] }
    //
    // "Returns a mutable reference to the aligned portion of the buffer."
    std::span<uint8_t> as_mut() {
        uint8_t *const base = buffer_.get();
        constexpr size_t alignment = alignof(ll::fuse_in_header);
        const size_t offset = alignment - (reinterpret_cast<uintptr_t>(base) % alignment);
        if (offset == alignment) {
            return std::span<uint8_t>(base, FUSE_READ_BUF_SIZE);
        }
        return std::span<uint8_t>(base, FUSE_READ_BUF_SIZE).subspan(offset);
    }

private:
    std::unique_ptr<uint8_t[]> buffer_;
};

} // namespace ovl::fuse
