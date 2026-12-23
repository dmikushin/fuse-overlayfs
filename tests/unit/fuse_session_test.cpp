// Unit tests of the session layer: the capability-log name table of fuser
// session.rs 431-446 (the "(1 << {bit})" numbering was a measured defect) and
// the FuseReadBuf alignment rule of read_buf.rs. No mount is involved.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>

#include <gtest/gtest.h>

#include "fuse/dev_fuse.hpp"
#include "fuse/ll/fuse_abi.hpp"
#include "fuse/ll/flags.hpp"
#include "fuse/read_buf.hpp"
#include "fuse/session.hpp"

// This test binary is linked with -Wl,--wrap=pthread_create (see
// tests/unit/CMakeLists.txt). Session::run() spawns its workers with a 2 MiB
// stack (Worker::RUST_DEFAULT_THREAD_STACK); the wrapper lets the session test
// fail the second worker's creation deterministically, which is the
// prlimit --as failure mode of reports/logflip.md without a memory limit.
namespace {
std::atomic<int> g_worker_creations{0};
std::atomic<int> g_fail_worker_after{-1};
} // namespace

extern "C" int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                                     void *(*start_routine)(void *), void *arg) noexcept;
extern "C" int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                                     void *(*start_routine)(void *), void *arg) noexcept {
    size_t stack_size = 0;
    if (attr != nullptr && ::pthread_attr_getstacksize(attr, &stack_size) == 0 &&
        stack_size == 2 * 1024 * 1024) {
        const int fail_after = g_fail_worker_after.load();
        if (fail_after >= 0 && g_worker_creations.fetch_add(1) >= fail_after) {
            return EAGAIN;
        }
    }
    return __real_pthread_create(thread, attr, start_routine, arg);
}

namespace ovl::fuse {

// session.cpp's capability-log name table (fuser session.rs 443-447), through
// the one-line test hook next to it.
std::string init_flag_name(unsigned bit);
// The capability-log "known" set of session.rs 440.
const ll::InitFlags kKnownInitFlags = [] {
    uint64_t bits = 0;
    for (unsigned bit = 0; bit <= 42; ++bit) {
        bits |= uint64_t{1} << bit;
    }
    return ll::InitFlags::from_bits_retain(bits);
}();

// The capability-log name table of session.cpp: every name fuser has sits on
// fuser's bit (measured defect: the table once printed "(1 << 37)" for
// FUSE_PASSTHROUGH and "(1 << 47)" for REQUEST_TIMEOUT).
TEST(fuse_session, capability_log_names_are_fusers_bit_order) {
    // fuser ll/flags/init_flags.rs, name -> bit. ll/flags.hpp carries the same
    // constants; the pair is what the table must match.
    const std::pair<const char *, uint64_t> expected[] = {
        {"FUSE_ASYNC_READ", 0},
        {"FUSE_POSIX_LOCKS", 1},
        {"FUSE_FILE_OPS", 2},
        {"FUSE_ATOMIC_O_TRUNC", 3},
        {"FUSE_EXPORT_SUPPORT", 4},
        {"FUSE_BIG_WRITES", 5},
        {"FUSE_DONT_MASK", 6},
        {"FUSE_SPLICE_WRITE", 7},
        {"FUSE_SPLICE_MOVE", 8},
        {"FUSE_SPLICE_READ", 9},
        {"FUSE_FLOCK_LOCKS", 10},
        {"FUSE_HAS_IOCTL_DIR", 11},
        {"FUSE_AUTO_INVAL_DATA", 12},
        {"FUSE_DO_READDIRPLUS", 13},
        {"FUSE_READDIRPLUS_AUTO", 14},
        {"FUSE_ASYNC_DIO", 15},
        {"FUSE_WRITEBACK_CACHE", 16},
        {"FUSE_NO_OPEN_SUPPORT", 17},
        {"FUSE_PARALLEL_DIROPS", 18},
        {"FUSE_HANDLE_KILLPRIV", 19},
        {"FUSE_POSIX_ACL", 20},
        {"FUSE_ABORT_ERROR", 21},
        {"FUSE_MAX_PAGES", 22},
        {"FUSE_CACHE_SYMLINKS", 23},
        {"FUSE_NO_OPENDIR_SUPPORT", 24},
        {"FUSE_EXPLICIT_INVAL_DATA", 25},
        {"FUSE_MAP_ALIGNMENT", 26},
        {"FUSE_SUBMOUNTS", 27},
        {"FUSE_HANDLE_KILLPRIV_V2", 28},
        {"FUSE_SETXATTR_EXT", 29},
        {"FUSE_INIT_EXT", 30},
        {"FUSE_INIT_RESERVED", 31},
        {"FUSE_SECURITY_CTX", 32},
        {"FUSE_HAS_INODE_DAX", 33},
        {"FUSE_CREATE_SUPP_GROUP", 34},
        {"FUSE_HAS_EXPIRE_ONLY", 35},
        {"FUSE_DIRECT_IO_ALLOW_MMAP", 36},
        {"FUSE_PASSTHROUGH", 37},
        {"FUSE_NO_EXPORT_SUPPORT", 38},
        {"FUSE_HAS_RESEND", 39},
        {"FUSE_ALLOW_IDMAP", 40},
        {"FUSE_OVER_IO_URING", 41},
        {"FUSE_REQUEST_TIMEOUT", 42},
    };
    static_assert(sizeof(expected) / sizeof(expected[0]) == 43);
    // ll/flags.hpp's constants: the ledger the table indexes into.
    EXPECT_EQ(ll::InitFlags::FUSE_PASSTHROUGH_.bits(), uint64_t{1} << 37);
    EXPECT_EQ(ll::InitFlags::FUSE_ALLOW_IDMAP_.bits(), uint64_t{1} << 40);
    EXPECT_EQ(ll::InitFlags::FUSE_OVER_IO_URING_.bits(), uint64_t{1} << 41);
    EXPECT_EQ(ll::InitFlags::FUSE_REQUEST_TIMEOUT_.bits(), uint64_t{1} << 42);
    for (const auto &entry : expected) {
        const char *name = entry.first;
        const uint64_t bit = entry.second;
        EXPECT_EQ(init_flag_name(static_cast<unsigned>(bit)), name) << "bit " << bit;
    }
    // Every bit above 42 and the unnamed ones below have no name in fuser: the
    // log prints "(1 << N)".
    EXPECT_EQ(init_flag_name(43), "(1 << 43)");
    EXPECT_EQ(init_flag_name(63), "(1 << 63)");
}

// read_buf.rs 22-36: as_mut() returns storage aligned like fuse_in_header.
TEST(fuse_session, read_buf_is_aligned_for_fuse_in_header) {
    FuseReadBuf buffer;
    for (int i = 0; i < 4; ++i) {
        const std::span<uint8_t> slice = buffer.as_mut();
        EXPECT_EQ(reinterpret_cast<uintptr_t>(slice.data()) % alignof(ll::fuse_in_header), 0u);
        EXPECT_GE(slice.size(), ovl::sys::MAX_WRITE_SIZE);
    }
    EXPECT_EQ(ovl::sys::MAX_WRITE_SIZE + 4096, FUSE_READ_BUF_SIZE);
}

// fuser: InitFlags::all() is the union of the NAMED flags (bits 0..=42), so a
// bit above 42 is not "known" and the log stays silent about it unless the
// kernel offers it. Measured defect: an all-bits known set logged 21 extra
// "(1 << N)" lines that the oracle never prints.
TEST(fuse_session, known_init_flags_are_the_named_bits_only) {
    EXPECT_TRUE(kKnownInitFlags.contains(ll::InitFlags::FUSE_REQUEST_TIMEOUT_));
    EXPECT_FALSE(kKnownInitFlags.intersects(ll::InitFlags::from_bits_retain(uint64_t{1} << 43)));
    EXPECT_FALSE(kKnownInitFlags.intersects(ll::InitFlags::from_bits_retain(~uint64_t{0} << 43)));
    EXPECT_EQ(kKnownInitFlags.bits(), (uint64_t{1} << 43) - 1);
}

namespace {

class SessionTestFilesystem : public Filesystem {
public:
    std::atomic<bool> destroyed{false};
    std::atomic<int> destroy_calls{0};
    std::atomic<int> lookup_calls{0};

    std::expected<void, int> init(const Request &, KernelConfig &) override { return {}; }
    void destroy() override {
        std::lock_guard<std::mutex> guard(lock_);
        destroy_calls.fetch_add(1);
        destroyed.store(true);
        // Notify under the lock so a waiter that sees `destroyed` and returns
        // cannot destroy the condition_variable while this call is still in
        // notify_all() (ThreadSanitizer reported exactly that on this test
        // when the notify was outside the lock).
        cv_.notify_all();
    }
    void lookup(const Request &, INodeNo, std::string_view, ReplyEntry reply) override {
        ++lookup_calls;
        reply.error(ll::Errno::ENOENT_);
    }

    bool wait_destroyed(std::chrono::milliseconds deadline) {
        std::unique_lock<std::mutex> guard(lock_);
        return cv_.wait_for(guard, deadline, [this] { return destroyed.load(); });
    }

private:
    std::mutex lock_;
    std::condition_variable cv_;
};

// A kernel-side socketpair stand-in for /dev/fuse (one packet per message, as
// SOCK_SEQPACKET gives, like the kernel's one request per read).
class SessionSocket {
public:
    SessionSocket() {
        int fds[2] = {-1, -1};
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds), 0) << ::strerror(errno);
        kernel_end_ = fds[0];
        session_end_ = fds[1];
        struct timeval tv{};
        tv.tv_sec = 5;
        EXPECT_EQ(::setsockopt(kernel_end_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)), 0);
    }
    ~SessionSocket() {
        if (kernel_end_ >= 0) {
            ::close(kernel_end_);
        }
    }
    SessionSocket(const SessionSocket &) = delete;
    SessionSocket &operator=(const SessionSocket &) = delete;

    int release_session_end() {
        const int fd = session_end_;
        session_end_ = -1;
        return fd;
    }
    void send(const std::vector<uint8_t> &bytes) {
        const ssize_t n = ::write(kernel_end_, bytes.data(), bytes.size());
        EXPECT_EQ(n, static_cast<ssize_t>(bytes.size()));
    }
    std::vector<uint8_t> receive() {
        std::vector<uint8_t> out(512, 0);
        const ssize_t n = ::recv(kernel_end_, out.data(), out.size(), 0);
        if (n <= 0) {
            return {};
        }
        out.resize(static_cast<size_t>(n));
        return out;
    }

private:
    int kernel_end_ = -1;
    int session_end_ = -1;
};

std::vector<uint8_t> fuse_packet(uint32_t opcode, uint64_t unique, uint64_t nodeid, uint32_t uid,
                                 std::string_view args = {}) {
    ll::fuse_in_header header{};
    header.len = static_cast<uint32_t>(sizeof(header) + args.size());
    header.opcode = opcode;
    header.unique = unique;
    header.nodeid = nodeid;
    header.uid = uid;
    header.gid = uid;
    header.pid = 4321;
    std::vector<uint8_t> out(sizeof(header));
    std::memcpy(out.data(), &header, sizeof(header));
    out.insert(out.end(), args.begin(), args.end());
    return out;
}

std::vector<uint8_t> init_packet(uint32_t uid) {
    ll::fuse_init_in init{};
    init.major = 7;
    init.minor = 8;
    init.max_readahead = 4096;
    std::vector<uint8_t> args(sizeof(init));
    std::memcpy(args.data(), &init, sizeof(init));
    return fuse_packet(static_cast<uint32_t>(ll::FuseOpcode::FUSE_INIT), 1, 0, uid,
                       std::string_view(reinterpret_cast<const char *>(args.data()), args.size()));
}

std::vector<uint8_t> lookup_packet(uint64_t unique, uint64_t nodeid, uint32_t uid,
                                   std::string_view name) {
    std::string args(name);
    args.push_back('\0');
    return fuse_packet(static_cast<uint32_t>(ll::FuseOpcode::FUSE_LOOKUP), unique, nodeid, uid,
                       args);
}

struct OutHeader {
    uint32_t len;
    int32_t error;
    uint64_t unique;
};

OutHeader parse_out_header(const std::vector<uint8_t> &bytes) {
    OutHeader out{};
    if (bytes.size() >= sizeof(out)) {
        std::memcpy(&out, bytes.data(), sizeof(out));
    }
    return out;
}

} // namespace

// session.rs 288-304 under a failed spawn: a worker created before the failing
// one is DETACHED when `?` drops the JoinHandles, and it keeps serving the
// connection (until the process exits or the mount goes away). Its state --
// the startup block and the FilesystemHolder -- must be its own, not a pointer
// into Session::run's stack and the Session the caller is about to destroy.
// Measured defect (prlimit --as in reports/logflip.md): the detached worker
// read the freed startup (log record with an empty thread name, binary garbage
// in a record) and dereferenced the freed holder (SIGSEGV).
TEST(fuse_session, failed_worker_spawn_leaves_the_started_worker_owning_its_state) {
    struct FailGuard {
        ~FailGuard() { g_fail_worker_after.store(-1); }
    } fail_guard;
    SessionSocket sock;
    SessionTestFilesystem fs;

    g_worker_creations.store(0);
    g_fail_worker_after.store(1); // first worker spawns, the second answers EAGAIN

    sock.send(init_packet(static_cast<uint32_t>(::geteuid())));
    Config config;
    config.acl = SessionACL::All;
    config.n_threads = 2;
    auto session =
        Session::from_fd(fs, DevFuse(sock.release_session_end()), SessionACL::All, config);
    ASSERT_TRUE(session.has_value()) << session.error();
    ASSERT_FALSE(sock.receive().empty()); // the INIT reply

    auto spawned = session->spawn();
    ASSERT_TRUE(spawned.has_value()) << spawned.error();
    auto joined = spawned->join();
    ASSERT_FALSE(joined.has_value());
    EXPECT_EQ(joined.error(),
              "event loop thread failed to start: Resource temporarily unavailable (os error 11)");

    // The bg thread is gone (join returned) and with it the Session; the
    // detached worker is still alive and must hold the FilesystemHolder.
    EXPECT_FALSE(fs.destroyed.load())
        << "the detached worker still serves the connection; destroy() must wait for it";
    if (fs.destroyed.load()) {
        return; // do not dereference state the old layout already freed
    }

    // The detached worker still serves: a LOOKUP reaches the filesystem.
    sock.send(lookup_packet(0x77, 1, static_cast<uint32_t>(::geteuid()), "x"));
    const OutHeader reply = parse_out_header(sock.receive());
    EXPECT_EQ(reply.len, 16u);
    EXPECT_EQ(reply.unique, 0x77u);
    EXPECT_EQ(reply.error, -ENOENT);
    EXPECT_EQ(fs.lookup_calls.load(), 1);

    // DESTROY ends the loop; the worker exits and its reference to the holder
    // is the last one, so destroy() runs now, exactly once.
    sock.send(fuse_packet(static_cast<uint32_t>(ll::FuseOpcode::FUSE_DESTROY), 0x78, 0,
                          static_cast<uint32_t>(::geteuid())));
    EXPECT_FALSE(sock.receive().empty());
    EXPECT_TRUE(fs.wait_destroyed(std::chrono::milliseconds(5000)));
    EXPECT_EQ(fs.destroy_calls.load(), 1);
}

} // namespace ovl::fuse
