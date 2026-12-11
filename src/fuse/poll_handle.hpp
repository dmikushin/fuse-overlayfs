// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 notify.rs 13-14: `#[derive(Copy, Clone, Debug)] pub struct
// PollHandle(pub u64)` -- "A handle to a pending `poll()` request."
//
// C++: notify.rs is SPLIT, only for include topology. PollHandle is needed by
// ll/request.rs (Poll::kernel_handle returns crate::notify::PollHandle) and by
// ll/notify.rs (Notification::new_poll), and those two layers must not include
// the high-level notify.hpp: it pulls error.hpp, channel.hpp, ll/mod.hpp and
// ll/notify.hpp, and the request layer comes first in some TUs, so an include
// back into notify.hpp hits its guard and leaves the type incomplete (measured
// by llreq1). The type therefore lives in this leaf header (ruling F2/F3), and
// notify.hpp includes it: ONE definition in the program, nameable from both
// layers. Nothing but constexpr members may be declared here -- no static data
// member, so the header needs no .cpp of its own.

#pragma once

#include <cstdint>

namespace ovl::fuse {

struct PollHandle {
    uint64_t v = 0;
    constexpr PollHandle() = default;
    constexpr PollHandle(uint64_t value) : v(value) {}
    constexpr operator uint64_t() const { return v; }
    friend constexpr bool operator==(const PollHandle &a, const PollHandle &b) { return a.v == b.v; }
    friend constexpr bool operator!=(const PollHandle &a, const PollHandle &b) { return a.v != b.v; }
};

// fuser: ll/request.rs 1378 `Poll::kernel_handle(&self) -> PollHandle` returns
// crate::notify::PollHandle (lib.rs `pub use crate::notify::PollHandle`), and
// ll/notify.rs 117 new_poll takes it: one type, two spellings.
namespace ll {

using ::ovl::fuse::PollHandle;

} // namespace ll

} // namespace ovl::fuse
