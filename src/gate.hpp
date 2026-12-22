// SPDX-License-Identifier: GPL-2.0-or-later
//
// WriteGate: lets the snapshot thread hold back every operation that changes
// the upper layer while it copies it.
//
// Each such operation of OverlayFs takes a Pass at its start, before any other
// lock, and gives it back when it ends. Constructing a Closed refuses new
// passes (their callers wait) and returns once the passes in use are back;
// destroying it lets the waiting callers go on. Reading operations never touch
// the gate.
//
// A holder of a Pass must not wait for the kernel to finish another request of
// this mount: a notifier's inval_inode waits for page locks a write() in
// progress holds, and that write() may be waiting here. Such a call is made
// after the Pass (and the inode lock, which other Pass holders wait for) is
// given back.
//
// Not a std::shared_mutex: glibc's prefers readers, so a steady stream of
// writes would keep Closed waiting for ever.

#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace ovl {

class WriteGate {
public:
    class Pass {
    public:
        explicit Pass(WriteGate &gate) : gate_(gate) {
            std::unique_lock<std::mutex> lock(gate_.mutex_);
            gate_.opened_.wait(lock, [this] { return !gate_.closed_; });
            ++gate_.active_;
        }
        ~Pass() { gate_.leave(); }
        Pass(const Pass &) = delete;
        Pass &operator=(const Pass &) = delete;

    private:
        WriteGate &gate_;
    };

    /// Wait until the gate is open and count one more operation.
    [[nodiscard]] Pass enter() { return Pass(*this); }

    /// The gate stays closed while this object lives.
    class Closed {
    public:
        explicit Closed(WriteGate &gate) : gate_(gate) {
            std::unique_lock<std::mutex> lock(gate_.mutex_);
            gate_.closed_ = true;
            gate_.drained_.wait(lock, [this] { return gate_.active_ == 0; });
        }
        ~Closed() {
            {
                std::lock_guard<std::mutex> lock(gate_.mutex_);
                gate_.closed_ = false;
            }
            gate_.opened_.notify_all();
        }
        Closed(const Closed &) = delete;
        Closed &operator=(const Closed &) = delete;

    private:
        WriteGate &gate_;
    };

private:
    void leave() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (--active_ == 0 && closed_) {
            drained_.notify_one();
        }
    }

    std::mutex mutex_;
    std::condition_variable opened_;  // waited on with mutex_
    std::condition_variable drained_; // waited on with mutex_
    bool closed_ = false;             // guarded by mutex_
    uint64_t active_ = 0;             // guarded by mutex_
};

} // namespace ovl
