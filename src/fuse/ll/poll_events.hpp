// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: poll_events.rs -- poll events for use with fuse poll operations.
// These correspond to the standard poll(2) events from libc.

#ifndef OVL_FUSE_LL_POLL_EVENTS_HPP
#define OVL_FUSE_LL_POLL_EVENTS_HPP

#include <cstdint>
#include <ostream>
#include <string>

namespace ovl::fuse::ll {

// fuser: bitflags! pub struct PollEvents: u32, the same constants and values.
class PollEvents {
public:
    constexpr PollEvents() = default;
    constexpr explicit PollEvents(uint32_t bits) : bits_(bits) {}
    static constexpr PollEvents from_bits_retain(uint32_t bits) { return PollEvents(bits); }
    constexpr uint32_t bits() const { return bits_; }
    constexpr bool is_empty() const { return bits_ == 0; }
    constexpr bool contains(PollEvents other) const { return (bits_ & other.bits_) == other.bits_; }
    constexpr bool intersects(PollEvents other) const { return (bits_ & other.bits_) != 0; }
    constexpr PollEvents &operator|=(PollEvents other) {
        bits_ |= other.bits_;
        return *this;
    }
    constexpr PollEvents &operator&=(PollEvents other) {
        bits_ &= other.bits_;
        return *this;
    }
    friend constexpr PollEvents operator|(PollEvents a, PollEvents b) {
        return PollEvents(a.bits_ | b.bits_);
    }
    friend constexpr PollEvents operator&(PollEvents a, PollEvents b) {
        return PollEvents(a.bits_ & b.bits_);
    }
    friend constexpr PollEvents operator~(PollEvents a) { return PollEvents(~a.bits_); }
    friend constexpr bool operator==(PollEvents a, PollEvents b) { return a.bits_ == b.bits_; }
    friend constexpr bool operator!=(PollEvents a, PollEvents b) { return a.bits_ != b.bits_; }

    /// There is data to read.
    static const PollEvents POLLIN;
    /// There is some exceptional condition on the file descriptor.
    static const PollEvents POLLPRI;
    /// Writing is now possible.
    static const PollEvents POLLOUT;
    /// Error condition.
    static const PollEvents POLLERR;
    /// Hang up.
    static const PollEvents POLLHUP;
    /// Invalid request: fd not open.
    static const PollEvents POLLNVAL;
    /// Normal data may be read.
    static const PollEvents POLLRDNORM;
    /// Priority data may be read.
    static const PollEvents POLLRDBAND;
    /// Normal data may be written.
    static const PollEvents POLLWRNORM;
    /// Priority data may be written.
    static const PollEvents POLLWRBAND;

    // fuser: impl Display for PollEvents: the decimal value.
    std::string fmt_flags() const { return std::to_string(bits_); }

private:
    uint32_t bits_ = 0;
};

inline std::string fmt_flags(PollEvents f) { return f.fmt_flags(); }
inline std::ostream &operator<<(std::ostream &os, PollEvents f) { return os << f.fmt_flags(); }

} // namespace ovl::fuse::ll

#endif // OVL_FUSE_LL_POLL_EVENTS_HPP
