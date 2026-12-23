// SPDX-License-Identifier: GPL-2.0-or-later
//
// See barrier.hpp.

#include "fuse/barrier.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <string>
#include <thread>
#include <vector>

#include "fuse/ll/notify.hpp"
#include "log.hpp"
#include "sys/stdfs.hpp"

namespace ovl::fuse {

RequestBarrier::RequestBarrier(ChannelSender sender, size_t workers)
    : sender_(std::move(sender)), workers_(workers),
      done_(std::make_unique<std::atomic<uint64_t>[]>(workers)) {}

void RequestBarrier::set_max_background(uint16_t value) {
    // The kernel lowers the value of an unprivileged mount to this parameter.
    // 16 is what any kernel grants, should it be unreadable.
    uint64_t cap = 16;
    if (const auto text =
            sys::stdfs::read_to_string("/sys/module/fuse/parameters/max_user_bgreq")) {
        std::from_chars(text->data(), text->data() + text->size(), cap);
    }
    max_background_ = std::min<uint64_t>(value, cap);
}

void RequestBarrier::reply(uint64_t unique) {
    uint64_t seen = replied_.load();
    while (seen < unique && !replied_.compare_exchange_weak(seen, unique)) {
    }
}

RequestBarrier::Asked RequestBarrier::ask(std::vector<uint64_t> &inodes) {
    while (!inodes.empty()) {
        const auto sent =
            ll::Notification::new_retrieve(asked_ + 1, ll::INodeNo(inodes.back()), 0, 0)
                .with_iovec(ll::FuseNotifyCode::FUSE_NOTIFY_RETRIEVE,
                            [this](auto slices) { return sender_.send(slices); });
        if (sent && *sent) {
            ++asked_;
            return Asked::Yes;
        }
        const FsError error = sent ? sent->error() : FsError::from_errno(sent.error());
        if (error.err != ENOENT) {
            LOG_WARN("fuse: notify_retrieve {}: {}", inodes.back(), error.to_string());
            return Asked::Failed;
        }
        inodes.pop_back();
    }
    return Asked::NobodyLeft;
}

bool RequestBarrier::settle(std::vector<uint64_t> inodes, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    const auto pause = [&] {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        return std::chrono::steady_clock::now() < deadline;
    };
    std::vector<uint64_t> before(workers_);
    for (;;) {
        const uint64_t read_before = read_.load();
        if (const Asked asked = ask(inodes); asked != Asked::Yes) {
            return asked == Asked::NobodyLeft;
        }
        while (replied_.load() < asked_) {
            if (!pause()) {
                return false;
            }
        }
        // All requests queued before the question are read now. A worker that
        // deals with one of them has not counted it yet: wait until each has
        // dealt with one more. An idle one needs a request for that.
        for (size_t i = 0; i < workers_; ++i) {
            before[i] = done_[i].load();
        }
        const auto idle = [&] {
            size_t n = 0;
            for (size_t i = 0; i < workers_; ++i) {
                const uint64_t done = done_[i].load();
                n += done == before[i] && done != RETIRED ? 1 : 0;
            }
            return n;
        };
        for (size_t left = idle(); left > 0; left = idle()) {
            // One wakes one worker; as many as are still missing.
            for (; left > 0; --left) {
                if (const Asked asked = ask(inodes); asked != Asked::Yes) {
                    return asked == Asked::NobodyLeft;
                }
            }
            if (!pause()) {
                return false;
            }
        }
        if (read_.load() - read_before + workers_ < max_background_) {
            return true;
        }
        if (!pause()) {
            return false;
        }
    }
}

} // namespace ovl::fuse
