// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser request.rs: RequestWithSender::from_bytes + dispatch + dispatch_req.
//
// fuser has no #[test] for request.rs (it tests reply.rs's byte vectors and
// ll/request.rs's parsing separately), so these cases exercise the one thing
// that ties the layers together: a request as the kernel sends it, dispatched
// to a Filesystem, answered through the channel the kernel would read.
//
// Every case builds a real packet (fuse_in_header + arguments), reads it back
// from a socketpair through session's Channel, dispatches it into a recording
// Filesystem, and compares the 16-byte fuse_out_header the kernel would get.

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "fuse/channel.hpp"
#include "fuse/dev_fuse.hpp"
#include "fuse/ll/fuse_abi.hpp"
#include "fuse/ll/request.hpp"
#include "fuse/request.hpp"
#include "fuse/session.hpp"

namespace {

using namespace ovl::fuse;

// What the filesystem was asked to do. Every method the test drives records
// here, so a case can assert both "was it called" and "with what".
struct Recorded {
    int lookup_calls = 0;
    INodeNo lookup_parent{};
    std::string lookup_name;
    int getattr_calls = 0;
    INodeNo getattr_ino{};
    int forget_calls = 0;
    uint64_t forget_nlookup = 0;
    std::vector<uint64_t> forget_nlookups;
};

class RecordingFilesystem : public Filesystem {
public:
    Recorded rec;

    void lookup(const Request & /*req*/, INodeNo parent, std::string_view name,
                ReplyEntry reply) override {
        ++rec.lookup_calls;
        rec.lookup_parent = parent;
        rec.lookup_name = std::string(name);
        reply.error(Errno::ENOENT_);
    }

    void getattr(const Request & /*req*/, INodeNo ino, std::optional<FileHandle> /*fh*/,
                 ReplyAttr reply) override {
        ++rec.getattr_calls;
        rec.getattr_ino = ino;
        reply.error(Errno::EIO_);
    }

    void forget(const Request & /*req*/, INodeNo /*ino*/, uint64_t nlookup) override {
        ++rec.forget_calls;
        rec.forget_nlookup = nlookup;
        rec.forget_nlookups.push_back(nlookup);
    }
};

// A socketpair stands in for /dev/fuse: the Channel writes replies on one end
// and the test reads the kernel's side of the other.
class KernelConnection {
public:
    // SOCK_SEQPACKET keeps one packet per read, like /dev/fuse ("The kernel
    // driver makes sure that we get exactly one request per read"); a stream
    // socket coalesces back-to-back packets and is only enough for a test that
    // sends one request.
    explicit KernelConnection(int type = SOCK_STREAM) {
        int fds[2] = {-1, -1};
        EXPECT_EQ(::socketpair(AF_UNIX, type, 0, fds), 0) << ::strerror(errno);
        kernel_end_ = fds[0];
        // A reply is written synchronously inside dispatch, so the test's read
        // must never block forever: a timeout means "nothing was answered",
        // which is exactly what the no-reply cases assert.
        struct timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        EXPECT_EQ(::setsockopt(kernel_end_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)), 0);
        channel_ = Channel(std::make_shared<const DevFuse>(fds[1]));
    }
    ~KernelConnection() {
        if (kernel_end_ >= 0) {
            ::close(kernel_end_);
        }
    }
    KernelConnection(const KernelConnection &) = delete;
    KernelConnection &operator=(const KernelConnection &) = delete;

    ChannelSender sender() const { return channel_.sender(); }
    Channel channel() const { return channel_; }

    // The kernel end stops sending but keeps reading: the session's loop sees
    // EOF after the packets already queued, and the replies it writes still
    // arrive here. (close() would make the replies fail with EPIPE.)
    void shutdown_write() { ::shutdown(kernel_end_, SHUT_WR); }

    // The kernel's side of the connection: one request packet, as the kernel
    // would write it.
    void send(const std::vector<uint8_t> &bytes) {
        const ssize_t n = ::write(kernel_end_, bytes.data(), bytes.size());
        EXPECT_EQ(n, static_cast<ssize_t>(bytes.size()));
    }

    // fuser's replies to the kernel are one write of one message; a stream
    // socketpair delivers the bytes in order, so read exactly `len` of them.
    std::vector<uint8_t> read_reply(size_t len) {
        std::vector<uint8_t> out(len, 0);
        size_t got = 0;
        while (got < len) {
            const ssize_t n = ::read(kernel_end_, out.data() + got, len - got);
            if (n <= 0) {
                return std::vector<uint8_t>(out.begin(), out.begin() + static_cast<long>(got));
            }
            got += static_cast<size_t>(n);
        }
        return out;
    }

private:
    int kernel_end_ = -1;
    Channel channel_;
};

// fuser: fuse_out_header (ll/fuse_abi.rs): len, error, unique.
struct OutHeader {
    uint32_t len;
    int32_t error;
    uint64_t unique;
};

OutHeader parse_out_header(const std::vector<uint8_t> &bytes) {
    OutHeader out{};
    EXPECT_GE(bytes.size(), sizeof(out));
    if (bytes.size() >= sizeof(out)) {
        std::memcpy(&out, bytes.data(), sizeof(out));
    }
    return out;
}

std::vector<uint8_t> packet(uint32_t opcode, uint64_t unique, uint64_t nodeid, uint32_t uid,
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

// A LOOKUP packet: the header plus the NUL-terminated name.
std::vector<uint8_t> lookup_packet(uint64_t unique, uint64_t nodeid, uint32_t uid,
                                   std::string_view name) {
    std::string args(name);
    args.push_back('\0');
    return packet(static_cast<uint32_t>(ll::FuseOpcode::FUSE_LOOKUP), unique, nodeid, uid, args);
}

// The session state dispatch reads, with the filesystem borrowed the way
// session.hpp borrows it (FilesystemHolder calls destroy() at scope end).
class EventLoop {
public:
    EventLoop(KernelConnection &conn, Filesystem &fs, SessionACL acl, uint32_t owner)
        : holder_(std::make_shared<FilesystemHolder>(fs)),
          loop_("test", conn.channel(), holder_, acl, owner) {}
    SessionEventLoop &get() { return loop_; }

private:
    // The shared holder SessionEventLoop::filesystem holds (the session's
    // shared_ptr clone); the loop and this fixture share the one holder.
    std::shared_ptr<FilesystemHolder> holder_;
    SessionEventLoop loop_;
};

std::optional<RequestWithSender> parse(KernelConnection &conn, const std::vector<uint8_t> &bytes) {
    return RequestWithSender::from_bytes(
        conn.sender(),
        std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
}

// fuser request.rs 122-129: a LOOKUP reaches Filesystem::lookup with the
// request's nodeid and the packet's name, and the reply the filesystem makes
// goes to the channel as a 16-byte fuse_out_header with the request's unique.
TEST(FuseRequest, dispatch_lookup) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::All, 0);

    const std::vector<uint8_t> bytes = lookup_packet(0x2a, 7, 1000, "hello");
    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value()) << "the packet did not parse";
    req->dispatch(loop.get());

    ASSERT_EQ(fs.rec.lookup_calls, 1);
    EXPECT_EQ(static_cast<uint64_t>(fs.rec.lookup_parent), 7u);
    EXPECT_EQ(fs.rec.lookup_name, "hello");

    const std::vector<uint8_t> reply = conn.read_reply(16);
    const OutHeader out = parse_out_header(reply);
    EXPECT_EQ(out.len, 16u);
    EXPECT_EQ(out.unique, 0x2au);
    EXPECT_EQ(out.error, -ENOENT);
}

// fuser request.rs 130-132: FORGET takes no reply at all, so nothing is
// written to the channel.
TEST(FuseRequest, forget_has_no_reply) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::All, 0);

    ll::fuse_forget_in arg{};
    arg.nlookup = 9;
    std::vector<uint8_t> bytes = packet(static_cast<uint32_t>(ll::FuseOpcode::FUSE_FORGET), 0x2b, 3,
                                        1000, std::string_view());
    bytes.resize(sizeof(ll::fuse_in_header));
    bytes.insert(bytes.end(), reinterpret_cast<const uint8_t *>(&arg),
                 reinterpret_cast<const uint8_t *>(&arg) + sizeof(arg));
    auto header = reinterpret_cast<ll::fuse_in_header *>(bytes.data());
    header->len = static_cast<uint32_t>(bytes.size());

    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());

    ASSERT_EQ(fs.rec.forget_calls, 1);
    EXPECT_EQ(fs.rec.forget_nlookup, 9u);
    EXPECT_TRUE(conn.read_reply(16).empty()) << "FORGET must not be answered";
}

// fuser request.rs 71: an opcode the parser does not know answers ENOSYS,
// without calling the filesystem.
TEST(FuseRequest, unknown_opcode_answers_enosys) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::All, 0);

    const std::vector<uint8_t> bytes = packet(999, 0x2c, 1, 1000);
    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());

    EXPECT_EQ(fs.rec.lookup_calls + fs.rec.getattr_calls + fs.rec.forget_calls, 0);
    const OutHeader out = parse_out_header(conn.read_reply(16));
    EXPECT_EQ(out.len, 16u);
    EXPECT_EQ(out.unique, 0x2cu);
    EXPECT_EQ(out.error, -ENOSYS);
}

// fuser request.rs 73-98: SessionACL::Owner admits only the owner's uid; a
// request from another uid answers EACCES and never reaches the filesystem.
TEST(FuseRequest, acl_owner_refuses_another_uid) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::Owner, 1000);

    const std::vector<uint8_t> bytes = lookup_packet(0x2d, 1, 2000, "x");
    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());

    EXPECT_EQ(fs.rec.lookup_calls, 0);
    const OutHeader out = parse_out_header(conn.read_reply(16));
    EXPECT_EQ(out.error, -EACCES);
}

// ... and admits the owner's own uid.
TEST(FuseRequest, acl_owner_admits_the_owner) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::Owner, 1000);

    const std::vector<uint8_t> bytes = lookup_packet(0x2e, 1, 1000, "x");
    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());

    EXPECT_EQ(fs.rec.lookup_calls, 1);
    const OutHeader out = parse_out_header(conn.read_reply(16));
    EXPECT_EQ(out.error, -ENOENT); // the filesystem answered, the ACL did not
}

// fuser request.rs 73-77: RootAndOwner admits root and the session owner, and
// refuses every other uid.
TEST(FuseRequest, acl_root_and_owner_admits_root) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::RootAndOwner, 1000);

    const std::vector<uint8_t> root_bytes = lookup_packet(0x2f, 1, 0, "x");
    auto req = parse(conn, root_bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());
    EXPECT_EQ(fs.rec.lookup_calls, 1);
    EXPECT_EQ(parse_out_header(conn.read_reply(16)).error, -ENOENT);

    KernelConnection conn2;
    RecordingFilesystem fs2;
    EventLoop loop2(conn2, fs2, SessionACL::RootAndOwner, 1000);
    const std::vector<uint8_t> other_bytes = lookup_packet(0x30, 1, 3000, "x");
    auto req2 = parse(conn2, other_bytes);
    ASSERT_TRUE(req2.has_value());
    req2->dispatch(loop2.get());
    EXPECT_EQ(fs2.rec.lookup_calls, 0);
    EXPECT_EQ(parse_out_header(conn2.read_reply(16)).error, -EACCES);
}

// fuser request.rs 100-104: with no filesystem attached dispatch answers EIO
// and logs "bug: filesystem must be initialized in dispatch_req".
TEST(FuseRequest, dispatch_without_a_filesystem_answers_eio) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::All, 0);
    loop.get().filesystem->fs = nullptr;

    const std::vector<uint8_t> bytes = lookup_packet(0x31, 1, 1000, "x");
    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());

    const OutHeader out = parse_out_header(conn.read_reply(16));
    EXPECT_EQ(out.error, -EIO);
}

// fuser RequestWithSender::new: bytes that do not hold a whole header are
// rejected before anything is dispatched.
TEST(FuseRequest, a_short_packet_is_rejected) {
    KernelConnection conn;
    const std::vector<uint8_t> bytes(8, 0);
    EXPECT_FALSE(parse(conn, bytes).has_value());
}

// fuser request.rs 457-462: BatchForget hands every node to batch_forget, and
// the default body falls back to forget for each (lib.rs 430-434). This is the
// case review could not check when it reviewed the dispatch files alone: it
// exercises BatchForget::nodes() and ForgetOne::slice_from_inner against a real
// packet, which is where the kernel's two fuse_forget_one records are laid out.
TEST(FuseRequest, batch_forget_falls_back_to_forget_per_node) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::All, 0);

    ll::fuse_batch_forget_in arg{};
    arg.count = 2;
    std::vector<uint8_t> bytes = packet(static_cast<uint32_t>(ll::FuseOpcode::FUSE_BATCH_FORGET),
                                        0x33, 1, 1000, std::string_view());
    bytes.resize(sizeof(ll::fuse_in_header));
    bytes.insert(bytes.end(), reinterpret_cast<const uint8_t *>(&arg),
                 reinterpret_cast<const uint8_t *>(&arg) + sizeof(arg));
    const ll::fuse_forget_one nodes[2] = {{11, 5}, {12, 7}};
    bytes.insert(bytes.end(), reinterpret_cast<const uint8_t *>(nodes),
                 reinterpret_cast<const uint8_t *>(nodes) + sizeof(nodes));
    auto header = reinterpret_cast<ll::fuse_in_header *>(bytes.data());
    header->len = static_cast<uint32_t>(bytes.size());

    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());

    EXPECT_EQ(fs.rec.forget_calls, 2) << "batch_forget did not fall back to forget";
    EXPECT_EQ(fs.rec.forget_nlookups, (std::vector<uint64_t>{5u, 7u}));
    EXPECT_TRUE(conn.read_reply(16).empty()) << "BatchForget must not be answered";
}

// ---------------------------------------------------------------------------
// The dispatch layer's rule (PLAN): it catches everything and replies. In Rust
// a failed allocation inside a filesystem method aborts the process; for a FUSE
// daemon that means every container using the mount loses the filesystem.
// ---------------------------------------------------------------------------

// A filesystem whose lookup fails the way a real one does under memory
// exhaustion: the std::string/vector its body allocates throws.
class ThrowingFilesystem : public Filesystem {
public:
    explicit ThrowingFilesystem(bool bad_alloc) : bad_alloc_(bad_alloc) {}

    int lookup_calls = 0;

    void lookup(const Request & /*req*/, INodeNo /*parent*/, std::string_view /*name*/,
                ReplyEntry /*reply*/) override {
        ++lookup_calls;
        if (bad_alloc_) {
            throw std::bad_alloc();
        }
        throw std::runtime_error("the filesystem's body failed");
    }

private:
    bool bad_alloc_;
};

// an allocation failure inside the filesystem: the request is answered, the
// dispatch returns, and nothing reaches the worker's pthread entry point
// (which would be std::terminate). The EIO is the reply object's own answer --
// it is destroyed unused while the exception unwinds (reply.rs 139-149) -- and
// dispatch does not write a second reply for the same unique.
TEST(FuseRequest, dispatch_bad_alloc_in_the_filesystem_answers_eio_once) {
    KernelConnection conn;
    ThrowingFilesystem fs(/*bad_alloc=*/true);
    EventLoop loop(conn, fs, SessionACL::All, 0);

    auto req = parse(conn, lookup_packet(0x40, 7, 1000, "hello"));
    ASSERT_TRUE(req.has_value());
    EXPECT_NO_THROW(req->dispatch(loop.get()));

    EXPECT_EQ(fs.lookup_calls, 1);
    const OutHeader out = parse_out_header(conn.read_reply(16));
    EXPECT_EQ(out.len, 16u);
    EXPECT_EQ(out.unique, 0x40u);
    EXPECT_EQ(out.error, -EIO);
    EXPECT_TRUE(conn.read_reply(16).empty()) << "one request gets exactly one reply";
}

// ... and the same for any other exception out of a filesystem method.
TEST(FuseRequest, dispatch_exception_in_the_filesystem_answers_eio_once) {
    KernelConnection conn;
    ThrowingFilesystem fs(/*bad_alloc=*/false);
    EventLoop loop(conn, fs, SessionACL::All, 0);

    auto req = parse(conn, lookup_packet(0x41, 7, 1000, "hello"));
    ASSERT_TRUE(req.has_value());
    EXPECT_NO_THROW(req->dispatch(loop.get()));

    EXPECT_EQ(fs.lookup_calls, 1);
    const OutHeader out = parse_out_header(conn.read_reply(16));
    EXPECT_EQ(out.unique, 0x41u);
    EXPECT_EQ(out.error, -EIO);
    EXPECT_TRUE(conn.read_reply(16).empty());
}

// The loop above dispatch: a request whose handling fails is answered and the
// loop goes on to the next one -- it is not the loop's verdict. The loop ends
// at the end of the connection (EOF, "Invalid request"), and both replies were
// written before that.
TEST(FuseRequest, event_loop_keeps_serving_after_a_failed_request) {
    // SEQPACKET: two requests queued back to back must stay two reads, as on
    // /dev/fuse (a stream socket would deliver them as one).
    KernelConnection conn(SOCK_SEQPACKET);
    ThrowingFilesystem fs(/*bad_alloc=*/true);
    EventLoop loop(conn, fs, SessionACL::All, 0);

    conn.send(lookup_packet(0x42, 1, 1000, "a"));
    conn.send(lookup_packet(0x43, 1, 1000, "b"));
    conn.shutdown_write();

    const std::expected<void, std::string> res = loop.get().event_loop();
    EXPECT_FALSE(res.has_value()) << "the loop ends at the end of the connection";

    EXPECT_EQ(fs.lookup_calls, 2) << "the loop stopped after the first failure";
    for (const uint64_t unique : {uint64_t{0x42}, uint64_t{0x43}}) {
        const OutHeader out = parse_out_header(conn.read_reply(16));
        EXPECT_EQ(out.unique, unique);
        EXPECT_EQ(out.error, -EIO);
    }
}

// fuser request.rs 121-128 + 137-160: GETATTR carries the inode in the header,
// so the filesystem sees the header's nodeid, not a parsed argument.
TEST(FuseRequest, dispatch_getattr_uses_the_header_nodeid) {
    KernelConnection conn;
    RecordingFilesystem fs;
    EventLoop loop(conn, fs, SessionACL::All, 0);

    ll::fuse_getattr_in arg{};
    std::vector<uint8_t> bytes = packet(static_cast<uint32_t>(ll::FuseOpcode::FUSE_GETATTR), 0x32,
                                        5, 1000, std::string_view());
    bytes.resize(sizeof(ll::fuse_in_header));
    bytes.insert(bytes.end(), reinterpret_cast<const uint8_t *>(&arg),
                 reinterpret_cast<const uint8_t *>(&arg) + sizeof(arg));
    auto header = reinterpret_cast<ll::fuse_in_header *>(bytes.data());
    header->len = static_cast<uint32_t>(bytes.size());

    auto req = parse(conn, bytes);
    ASSERT_TRUE(req.has_value());
    req->dispatch(loop.get());

    ASSERT_EQ(fs.rec.getattr_calls, 1);
    EXPECT_EQ(static_cast<uint64_t>(fs.rec.getattr_ino), 5u);
    const OutHeader out = parse_out_header(conn.read_reply(16));
    EXPECT_EQ(out.unique, 0x32u);
    EXPECT_EQ(out.error, -EIO);
}

} // namespace
