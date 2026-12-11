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
#include <new>
#include <span>
#include <sys/mman.h>
#include <utility>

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
    // C++ deviation from fuser's `vec![0; BUFFER_SIZE]` (measured, see below):
    // the storage is ONE anonymous mapping, not the allocator. A loop thread
    // calls this before its first read (fuser's placement, session.rs 520-522)
    // while the pool loop is still creating the workers, and at this size the
    // C++ allocator is the expensive way to get 16 MiB:
    //   malloc(16 MiB) in a fresh thread creates the thread's malloc arena and
    //   then a 64 MiB arena heap, mprotecting 16.6 MiB of it -- 400-500 us
    //   (measured: `setup fuser-N ... alloc_us=450-1400` with OVL_SPAWN_TRACE),
    //   and the pool loop's next pthread_create stalls 0.3-1.0 ms behind it
    //   (measured: `create_us` spikes; 32 workers took 6.4-6.6 ms here against
    //   the Rust oracle's ~2 ms, so test-fix-F8-threads saw 13-24 of 35 tasks).
    //   calloc -- the literal spelling of `vec![0; n]` -- is worse (memset of
    //   16 MiB per worker: the pool takes 6.5-8.8 ms), and keeping the
    //   allocation but doing it on the pool loop is worst of all (400 us of
    //   arena work every third buffer, ~4.6 ms serialized).
    //   mmap costs ~10 us of kernel work, creates no allocator state at all,
    //   and every create stays flat (a 60-line reproduction of this loop's
    //   shape: 1.1-1.3 ms with mappings against 2.6-3.2 ms with malloc and
    //   stalls of 0.5-1.1 ms). Measured in the daemon: pool complete 4.9-5.4 ms
    //   after exec and test-fix-F8-threads 10/10 in --ns, against the oracle's
    //   4.0-4.3 ms.
    // The bytes behave as Rust's do: private, zero-filled, and faulted in only
    // on first touch (Rust's buffer is a 16 MiB window of its thread's arena
    // heap, mprotected on the same lazy terms -- measured in the oracle's
    // strace: mprotect of 16.6 MiB, one per worker). Nothing here reads a byte
    // before read(2) has filled it, so no zeroing is lost.
    FuseReadBuf() : buffer_(Mapping::make()) {}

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
    // The one mapping the buffer lives in. Move-only: Rust's Vec is moved into
    // the loop, and a copy would need a second 16 MiB mapping.
    class Mapping {
    public:
        // FuseReadBuf::new() has no failure path in Rust: `vec![0; n]` aborts
        // the process when the allocator cannot serve it. So does this; a
        // bad_alloc is what operator new -- the previous spelling -- threw
        // here, and no caller catches it.
        static Mapping make() {
            void *const p = ::mmap(nullptr, FUSE_READ_BUF_SIZE, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) {
                throw std::bad_alloc();
            }
            return Mapping(static_cast<uint8_t *>(p));
        }

        Mapping(const Mapping &) = delete;
        Mapping &operator=(const Mapping &) = delete;
        Mapping(Mapping &&other) noexcept : base_(std::exchange(other.base_, nullptr)) {}
        Mapping &operator=(Mapping &&other) noexcept {
            if (this != &other) {
                release();
                base_ = std::exchange(other.base_, nullptr);
            }
            return *this;
        }
        ~Mapping() { release(); }

        uint8_t *get() const { return base_; }

    private:
        explicit Mapping(uint8_t *base) : base_(base) {}
        void release() {
            if (base_ != nullptr) {
                (void)::munmap(base_, FUSE_READ_BUF_SIZE);
                base_ = nullptr;
            }
        }

        uint8_t *base_ = nullptr;
    };

    Mapping buffer_;
};

} // namespace ovl::fuse
