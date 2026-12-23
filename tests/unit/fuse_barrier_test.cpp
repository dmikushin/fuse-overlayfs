// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuse::RequestBarrier against a kernel played by a thread: it reads the
// FUSE_NOTIFY_RETRIEVE questions from one end of a socketpair and answers each
// as the one worker's event loop does.

#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include "fuse/barrier.hpp"
#include "fuse/ll/fuse_abi.hpp"

namespace {

using namespace std::chrono_literals;
namespace abi = ovl::fuse::ll;

class Kernel {
public:
    /// ON_QUESTION(n): what else happens before the n-th question is answered.
    /// Worker 0 of WORKERS answers; the others do nothing.
    explicit Kernel(std::function<void(ovl::fuse::RequestBarrier &, int)> on_question,
                    size_t workers = 1) {
        int fds[2] = {-1, -1};
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds), 0);
        device_ = std::make_shared<const ovl::fuse::DevFuse>(fds[0]);
        fd_ = fds[1];
        barrier = std::make_unique<ovl::fuse::RequestBarrier>(ovl::fuse::Channel(device_).sender(),
                                                              workers);
        thread_ = std::thread([this, on_question = std::move(on_question)] {
            char buf[256];
            while (::read(fd_, buf, sizeof buf) > 0) {
                abi::fuse_notify_retrieve_out question{};
                std::memcpy(&question, buf + sizeof(abi::fuse_out_header), sizeof question);
                on_question(*barrier, ++questions);
                barrier->begin();
                barrier->end(0);
                barrier->reply(question.notify_unique);
            }
        });
    }
    ~Kernel() { join(); }
    void join() {
        if (thread_.joinable()) {
            ::shutdown(fd_, SHUT_RDWR);
            thread_.join();
            ::close(fd_);
        }
    }

    std::unique_ptr<ovl::fuse::RequestBarrier> barrier;
    int questions = 0; ///< after join()

private:
    std::shared_ptr<const ovl::fuse::DevFuse> device_;
    int fd_ = -1;
    std::thread thread_;
};

// A round is two questions or more: the one queued behind the write-backs and
// those that wake the idle worker.
TEST(RequestBarrier, one_round_when_fewer_than_max_background_were_read) {
    Kernel kernel([](auto &, int) {});
    kernel.barrier->set_max_background(16);
    EXPECT_TRUE(kernel.barrier->settle({7}, 5s));
    kernel.join();
    EXPECT_GE(kernel.questions, 2);
}

// As many requests as max_background were read before the reply: some may have
// waited outside the queue, behind the question. The barrier asks again, until
// a round, two questions, saw fewer.
TEST(RequestBarrier, asks_again_while_max_background_requests_are_read) {
    constexpr int busy = 5;
    Kernel kernel([](auto &barrier, int n) {
        for (int i = 0; n <= busy && i < 16; ++i) {
            barrier.begin();
            barrier.end(0);
        }
    });
    kernel.barrier->set_max_background(16);
    EXPECT_TRUE(kernel.barrier->settle({7}, 5s));
    kernel.join();
    EXPECT_GE(kernel.questions, busy + 2);
}

// A worker that got no receive buffer exits and the session serves on without
// it (Session::run): the barrier must not wait for it.
TEST(RequestBarrier, a_worker_that_never_started_is_not_waited_for) {
    Kernel kernel([](auto &, int) {}, 2);
    kernel.barrier->set_max_background(16);
    EXPECT_FALSE(kernel.barrier->settle({7}, 50ms)); // it may still be at work
    kernel.barrier->retire(1);
    EXPECT_TRUE(kernel.barrier->settle({7}, 5s));
}

// It never gets below max_background: "not flushed", at the limit.
TEST(RequestBarrier, gives_up_at_the_limit) {
    Kernel kernel([](auto &, int) {});
    kernel.barrier->set_max_background(1);
    const auto began = std::chrono::steady_clock::now();
    EXPECT_FALSE(kernel.barrier->settle({7}, 50ms));
    EXPECT_GE(std::chrono::steady_clock::now() - began, 50ms);
    kernel.join();
    EXPECT_GE(kernel.questions, 4);
}

} // namespace
