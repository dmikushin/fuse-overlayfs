// SPDX-License-Identifier: GPL-2.0-or-later
//
// RequestBarrier: wait until every request the kernel had queued on this
// connection is answered. Not in fuser.
//
// inval_inode writes the dirty pages of an inode back and waits for them, but
// (Linux 6.12) not for a write-back that had already begun: its page is
// clean and its FUSE_WRITE may still be queued (24 of 100 such stores were
// missing from a snapshot taken right after the inval_inode). The kernel hands
// requests out in the order it queued them, and answers FUSE_NOTIFY_RETRIEVE
// with a FUSE_NOTIFY_REPLY queued behind them: when that one is read, all of
// them have been read, and each is done once its worker is.
//
// Background requests (write-backs among them) wait outside that queue while
// max_background of them are unanswered. That can only have been so if as many
// requests were read before the reply or in work when it was asked for, so the
// barrier counts them and, when there were too many, asks again.
//
// One round is enough: a store into a page whose FUSE_WRITE is unanswered waits
// for it (page_mkwrite), so no second write-back can queue up behind the first.

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "fuse/channel.hpp"

namespace ovl::fuse {

class RequestBarrier {
public:
    RequestBarrier(ChannelSender sender, size_t workers);

    /// What the kernel was told in the INIT reply (it may use less, see .cpp).
    void set_max_background(uint16_t value);

    // For the event loop WORKER: a request was read; it is dealt with. A
    // FUSE_NOTIFY_REPLY is passed to reply() and answered by nobody.
    void begin() { read_.fetch_add(1); }
    void reply(uint64_t unique);
    void end(size_t worker) { done_[worker].fetch_add(1); }
    /// WORKER exits without having read a request, and never will.
    void retire(size_t worker) { done_[worker].store(RETIRED); }

    /// Whether every write-back queued before the call for one of the regular
    /// files INODES was answered within LIMIT. The kernel takes the question for
    /// a regular file it knows only (EINVAL for a directory, the root included);
    /// when it knows none of them any more, their last close waited for their
    /// write-backs. For one caller at a time, not an event loop.
    bool settle(std::vector<uint64_t> inodes, std::chrono::milliseconds limit);

private:
    enum class Asked { Yes, NobodyLeft, Failed };
    /// Send one question, dropping the INODES the kernel does not know.
    Asked ask(std::vector<uint64_t> &inodes);

    static constexpr uint64_t RETIRED = ~uint64_t{0};

    ChannelSender sender_;
    const size_t workers_;
    /// Requests each worker has dealt with (or RETIRED), and all have read.
    std::unique_ptr<std::atomic<uint64_t>[]> done_;
    std::atomic<uint64_t> read_{0};
    /// The last FUSE_NOTIFY_RETRIEVE sent and the last one replied to.
    uint64_t asked_ = 0;
    std::atomic<uint64_t> replied_{0};
    uint64_t max_background_ = 0;
};

} // namespace ovl::fuse
