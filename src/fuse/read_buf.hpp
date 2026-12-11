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
    // C++ deviation (measured, mnt): `vec![0; n]` is calloc, i.e. lazily zeroed
    // pages, while std::vector<uint8_t>(n) value-initializes and the
    // allocation then TOUCHES all 16 MiB: 4.8 ms of page faults before the
    // first read, once per session AND once per worker (512 MiB of eager
    // zeroing for threads=32), which put the workers after the mount the
    // kernel makes visible (test-fix-F8-threads). make_unique_for_overwrite is
    // the C++ spelling of calloc's promise: the bytes are unspecified until
    // read(2) fills them, and nothing here reads them before that.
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
        constexpr size_t alignment = alignof(ll::fuse_in_header);
        const size_t offset = alignment - (reinterpret_cast<uintptr_t>(buffer_.get()) % alignment);
        if (offset == alignment) {
            return std::span<uint8_t>(buffer_.get(), FUSE_READ_BUF_SIZE);
        }
        return std::span<uint8_t>(buffer_.get(), FUSE_READ_BUF_SIZE).subspan(offset);
    }

    // The buffer before its pages exist.
    //
    // C++ deviation (measured): a 16 MiB anonymous mapping faults in only when
    // touched, and the first touch costs ~0.2 ms of kernel work per 2 MiB
    // block. Allocated in a loop thread, that fault storm competes with the
    // pool loop's next pthread_create (OVL_SPAWN_TRACE: ~15 stalls of
    // 0.5-1.4 ms, pool complete 5-10 ms after the mount; the Rust oracle's ~2
    // MiB stacks and lazily faulted heap finish in ~2 ms). The pool loop
    // therefore makes the memory, MOVES it to worker N's thread, and the
    // thread WIRES a duplicate of worker N's /dev/fuse with it (channel.rs'
    // Arc piece, one fcntl) so the read faults it in on the thread that is
    // about to use it. Nothing about the bytes changes: they are unspecified
    // until read(2) fills them.
    class Mut {
    public:
        Mut() = default;
        explicit Mut(std::unique_ptr<uint8_t[]> memory) : memory_(std::move(memory)) {}
        Mut(Mut &&) noexcept = default;
        Mut &operator=(Mut &&) noexcept = default;
        Mut(const Mut &) = delete;
        Mut &operator=(const Mut &) = delete;

        // The storage ownership (what FuseReadBuf holds once wired).
        std::unique_ptr<uint8_t[]> take() { return std::move(memory_); }
        bool has_value() const { return memory_ != nullptr; }

    private:
        std::unique_ptr<uint8_t[]> memory_;
    };

    // A FuseReadBuf over EXISTING storage (no allocation): the pool loop makes
    // the memory before the thread exists.
    explicit FuseReadBuf(std::unique_ptr<uint8_t[]> memory) : buffer_(std::move(memory)) {}
    // The move described above: the worker thread takes the pool loop's memory.
    explicit FuseReadBuf(Mut pending) : buffer_(pending.take()) {}
    // The storage without the object, for the move described above.
    std::unique_ptr<uint8_t[]> into_storage() { return std::move(buffer_); }

private:
    std::unique_ptr<uint8_t[]> buffer_;
};

} // namespace ovl::fuse
