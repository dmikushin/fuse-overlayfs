// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: ll/argument.rs -- argument decomposition for FUSE operation requests.
//
// Helper to decompose a slice of binary data (incoming FUSE request) into multiple data
// structures (request arguments).
//
// C++ shape: fuser's `T: FromBytes + KnownLayout + Immutable` bound (zerocopy) is "T is one of the
// wire structs of ll/fuse_abi.hpp", which are plain structs of fixed-size integers. fetch<T>()
// reinterprets the aligned prefix of the remaining bytes as a T (fuser does the same through
// zerocopy::Ref::from_prefix). zerocopy has three failure modes and C++ keeps all three:
//   ConvertError::Size(_)      not enough bytes left      -> nullptr / std::nullopt
//   ConvertError::Alignment(_) "Data unaligned"            -> fuser panics (programmer error, only
//                                                             reachable with a misaligned buffer)
//                                                             C++ returns the failure value as
//                                                             well, because the process must never
//                                                             crash (AGENTS.md); a caller treats it
//                                                             as malformed data and answers EINVAL.
//   ConvertError::Validity     impossible for an integer   -> no C++ equivalent
// The kernel's buffer is 8-byte aligned (the session reads into an aligned buffer), so alignment
// cannot fail for a kernel request.

#ifndef OVL_FUSE_LL_ARGUMENT_HPP
#define OVL_FUSE_LL_ARGUMENT_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

namespace ovl::fuse::ll {

/// An iterator that can be used to fetch typed arguments from a byte slice.
class ArgumentIterator {
public:
    /// Create a new argument iterator for the given byte slice.
    explicit ArgumentIterator(std::span<const uint8_t> data) : data_(data) {}
    ArgumentIterator(const uint8_t *data, size_t len) : data_(data, len) {}

    /// Returns the size of the remaining data.
    size_t len() const { return data_.size(); }

    /// Fetch a slice of all remaining bytes.
    std::span<const uint8_t> fetch_all() {
        const std::span<const uint8_t> bytes = data_;
        data_ = {};
        return bytes;
    }

    /// Fetch a typed argument. Returns `nullptr` if there's not enough data left (and, unlike
    /// fuser, on an alignment error: see the file comment).
    template <class T> const T *fetch() {
        const std::span<const uint8_t> bytes = data_;
        if (bytes.size() < sizeof(T) ||
            reinterpret_cast<uintptr_t>(bytes.data()) % alignof(T) != 0) {
            return nullptr;
        }
        const T *arg = reinterpret_cast<const T *>(bytes.data());
        data_ = bytes.subspan(sizeof(T));
        return arg;
    }

    /// Fetch a slice of typed of arguments. Returns `std::nullopt` if there's not enough data left.
    /// An empty slice of a present argument is a value (an empty span), not a failure -- as in
    /// fuser, where `fetch_slice(0)` succeeds with an empty slice.
    template <class T> std::optional<std::span<const T>> fetch_slice(size_t count) {
        const std::span<const uint8_t> bytes = data_;
        if (count > bytes.size() / sizeof(T) ||
            reinterpret_cast<uintptr_t>(bytes.data()) % alignof(T) != 0) {
            return std::nullopt;
        }
        const size_t used = count * sizeof(T);
        const std::span<const T> args(reinterpret_cast<const T *>(bytes.data()), count);
        data_ = bytes.subspan(used);
        return args;
    }

    /// Fetch a (zero-terminated) string (can be non-utf8). Returns `std::nullopt` if there's not
    /// enough data left or no zero-termination could be found.
    std::optional<std::string_view> fetch_str() {
        const std::span<const uint8_t> bytes = data_;
        const void *nul = std::memchr(bytes.data(), 0, bytes.size());
        if (nul == nullptr) {
            return std::nullopt;
        }
        const size_t at = static_cast<size_t>(static_cast<const uint8_t *>(nul) - bytes.data());
        data_ = bytes.subspan(at + 1);
        return std::string_view(reinterpret_cast<const char *>(bytes.data()), at);
    }

private:
    std::span<const uint8_t> data_;
};

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_ARGUMENT_HPP
