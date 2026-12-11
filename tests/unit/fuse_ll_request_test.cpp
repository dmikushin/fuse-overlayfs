// Port of the #[cfg(test)] module of fuser 0.17.0 src/ll/request.rs (lines 2218-2336):
// the same four tests with the same names and the same assertions, plus tests that pin
// the exact bytes of the strings this file's Display impls produce (they are compared
// with tools/fmt_oracle.rs, a rustc program that prints the same `{:?}`, `{:#x}` and
// `{:#05o}` formats with fuser's type declarations) and of the INIT reply payload.
//
// The packets below are fuser's own byte vectors. Rust marks them `AlignedData<[u8; N]>`
// (#[repr(align(8))]) because zerocopy refuses to cast a misaligned prefix; C++ spells
// that `alignas(8)`.

#include "fuse/ll/request.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <variant>
#include <string>
#include <string_view>

#include "fuse/filesystem.hpp"
#include "fuse/ll/reply.hpp" // ll::ResponseData: the type Init::reply returns

namespace {

using ovl::fuse::ll::Access;
using ovl::fuse::ll::AnyRequest;
using ovl::fuse::ll::Create;
using ovl::fuse::ll::format;
using ovl::fuse::ll::fuse_access_in;
using ovl::fuse::ll::fuse_create_in;
using ovl::fuse::ll::fuse_in_header;
using ovl::fuse::ll::fuse_init_in;
using ovl::fuse::ll::fuse_init_out;
using ovl::fuse::ll::fuse_open_in;
using ovl::fuse::ll::Init;
using ovl::fuse::ll::InitFlags;
using ovl::fuse::ll::INodeNo;
using ovl::fuse::ll::KernelConfig;
using ovl::fuse::ll::MkNod;
using ovl::fuse::ll::Open;
using ovl::fuse::ll::Operation;
using ovl::fuse::ll::OperationPayload;
using ovl::fuse::ll::RequestError;
using ovl::fuse::ll::RequestErrorKind;
using ovl::fuse::ll::RequestId;
using ovl::fuse::ll::Version;

// fuser: #[cfg(target_endian = "little")] const INIT_REQUEST: AlignedData<[u8; 104]>.
// C++: this port targets little-endian Linux; fuser's `big` copy of the vector is not
// translated, and it could not pass fuser's own assertion anyway (its max_readahead field
// is 0x0 while the test expects 4096).
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "fuse_ll_request_test: little-endian");
alignas(8) const std::uint8_t INIT_REQUEST[104] = {
    // decimal 104 == hex 0x68
    0x68,
    0x00,
    0x00,
    0x00,
    0x1a,
    0x00,
    0x00,
    0x00, // len, opcode
    0x0d,
    0xf0,
    0xad,
    0xba,
    0xef,
    0xbe,
    0xad,
    0xde, // unique
    0x88,
    0x77,
    0x66,
    0x55,
    0x44,
    0x33,
    0x22,
    0x11, // nodeid
    0x0d,
    0xd0,
    0x01,
    0xc0,
    0xfe,
    0xca,
    0x01,
    0xc0, // uid, gid
    0x5e,
    0xba,
    0xde,
    0xc0,
    0x00,
    0x00,
    0x00,
    0x00, // pid, padding
    0x07,
    0x00,
    0x00,
    0x00,
    0x08,
    0x00,
    0x00,
    0x00, // major, minor
    0x00,
    0x10,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00, // max_readahead, flags
    0x00,
    0x00,
    0x00,
    0x00, // flags2
    // eleven unused fields
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
};

alignas(8) const std::uint8_t MKNOD_REQUEST[64] = {
    0x40, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, // len, opcode
    0x0d, 0xf0, 0xad, 0xba, 0xef, 0xbe, 0xad, 0xde, // unique
    0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, // nodeid
    0x0d, 0xd0, 0x01, 0xc0, 0xfe, 0xca, 0x01, 0xc0, // uid, gid
    0x5e, 0xba, 0xde, 0xc0, 0x00, 0x00, 0x00, 0x00, // pid, padding
    0xa4, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // mode, rdev
    0xed, 0x01, 0x00, 0x00, 0xe7, 0x03, 0x00, 0x00, // umask, padding
    0x66, 0x6f, 0x6f, 0x2e, 0x74, 0x78, 0x74, 0x00, // name
};

std::string_view bytes(const std::uint8_t *data, std::size_t size) {
    return std::string_view(reinterpret_cast<const char *>(data), size);
}

} // namespace

// fuser: fn short_read_header()
TEST(LlRequest, test_short_read_header) {
    auto parsed = ovl::fuse::ll::any_request_from(bytes(INIT_REQUEST, 20));
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().kind(), RequestErrorKind::ShortReadHeader);
    EXPECT_EQ(parsed.error().a(), 20u);
}

// fuser: fn short_read()
TEST(LlRequest, test_short_read) {
    auto parsed = ovl::fuse::ll::any_request_from(bytes(INIT_REQUEST, 48));
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().kind(), RequestErrorKind::ShortRead);
    EXPECT_EQ(parsed.error().a(), 48u);
    EXPECT_EQ(parsed.error().b(), 104u);
}

// fuser: fn init()
TEST(LlRequest, test_init) {
    auto parsed = ovl::fuse::ll::any_request_from(bytes(INIT_REQUEST, sizeof(INIT_REQUEST)));
    ASSERT_TRUE(parsed.has_value());
    const AnyRequest &req = *parsed;
    EXPECT_EQ(req.header->len, 104u);
    EXPECT_EQ(req.header->opcode, 26u);
    EXPECT_EQ(req.unique(), RequestId(0xdeadbeefbaadf00dULL));
    EXPECT_EQ(req.nodeid(), INodeNo(0x1122334455667788ULL));
    EXPECT_EQ(req.uid(), 0xc001d00dU);
    EXPECT_EQ(req.gid(), 0xc001cafeU);
    EXPECT_EQ(req.pid(), 0xc0deba5eU);
    auto op = req.operation();
    ASSERT_TRUE(op.has_value());
    const auto *x = std::get_if<ovl::fuse::ll::Init>(&op->payload);
    ASSERT_NE(x, nullptr) << "Unexpected request operation";
    EXPECT_EQ(x->version(), Version(7, 8));
    EXPECT_EQ(x->max_readahead(), 4096u);
}

// fuser: fn mknod()
TEST(LlRequest, test_mknod) {
    auto parsed = ovl::fuse::ll::any_request_from(bytes(MKNOD_REQUEST, sizeof(MKNOD_REQUEST)));
    ASSERT_TRUE(parsed.has_value());
    const AnyRequest &req = *parsed;
    EXPECT_EQ(req.header->len, 64u);
    EXPECT_EQ(req.header->opcode, 8u);
    EXPECT_EQ(req.unique(), RequestId(0xdeadbeefbaadf00dULL));
    EXPECT_EQ(req.nodeid(), INodeNo(0x1122334455667788ULL));
    EXPECT_EQ(req.uid(), 0xc001d00dU);
    EXPECT_EQ(req.gid(), 0xc001cafeU);
    EXPECT_EQ(req.pid(), 0xc0deba5eU);
    auto op = req.operation();
    ASSERT_TRUE(op.has_value());
    const auto *x = std::get_if<MkNod>(&op->payload);
    ASSERT_NE(x, nullptr) << "Unexpected request operation";
    EXPECT_EQ(x->mode(), 0x1a4u);  // 0o644
    EXPECT_EQ(x->umask(), 0x1edu); // 0o755
    EXPECT_EQ(x->name(), std::string_view("foo.txt"));
}

// fuser: ll/request.rs 1636-1642 -- a packet whose opcode is not a FUSE operation is
// RequestError::UnknownOperation(opcode), not InsufficientData.
TEST(LlRequest, test_unknown_opcode) {
    std::uint8_t packet[sizeof(MKNOD_REQUEST)];
    std::memcpy(packet, MKNOD_REQUEST, sizeof(packet));
    // opcode 7 has no fuse_opcode enumerator (the kernel reserves it).
    packet[4] = 7;
    auto parsed = ovl::fuse::ll::any_request_from(bytes(packet, sizeof(packet)));
    ASSERT_TRUE(parsed.has_value());
    auto op = parsed->operation();
    ASSERT_FALSE(op.has_value());
    EXPECT_EQ(op.error().kind(), RequestErrorKind::UnknownOperation);
    EXPECT_EQ(op.error().a(), 7u);
}

// fuser: op::parse returns None (InsufficientData) when an argument is missing: MKNOD
// without its name.
TEST(LlRequest, test_insufficient_data) {
    std::uint8_t packet[48];
    std::memcpy(packet, MKNOD_REQUEST, sizeof(packet));
    // Announce the truncated length, so the packet is well-formed but the name is absent.
    const std::uint32_t len = 48;
    std::memcpy(packet, &len, sizeof(len));
    auto parsed = ovl::fuse::ll::any_request_from(bytes(packet, sizeof(packet)));
    ASSERT_TRUE(parsed.has_value());
    auto op = parsed->operation();
    ASSERT_FALSE(op.has_value());
    EXPECT_EQ(op.error().kind(), RequestErrorKind::InsufficientData);
}

// The Display strings below are the output of tools/fmt_oracle.rs for the same formats
// (a Rust tuple newtype's `{:?}` is `Name(payload)`), which is what fuser prints.
TEST(LlRequest, test_display_operation) {
    auto parsed = ovl::fuse::ll::any_request_from(bytes(MKNOD_REQUEST, sizeof(MKNOD_REQUEST)));
    ASSERT_TRUE(parsed.has_value());
    auto op = parsed->operation();
    ASSERT_TRUE(op.has_value());
    EXPECT_EQ(op->format(), "MKNOD name \"foo.txt\", mode 0o644, rdev 0");
    // AnyRequest: "FUSE({:3}) ino {:#018x} {}" (rust {:3} of a 20-digit number adds nothing).
    EXPECT_EQ(format(*parsed), "FUSE(16045690984229367821) ino 0x1122334455667788 "
                               "MKNOD name \"foo.txt\", mode 0o644, rdev 0");
}

TEST(LlRequest, test_display_init) {
    auto parsed = ovl::fuse::ll::any_request_from(bytes(INIT_REQUEST, sizeof(INIT_REQUEST)));
    ASSERT_TRUE(parsed.has_value());
    auto op = parsed->operation();
    ASSERT_TRUE(op.has_value());
    EXPECT_EQ(op->format(), "INIT kernel ABI 7.8, capabilities 0x0, max readahead 4096");
}

// fuser prints `{:?}` of an ArgumentIterator-shaped request without an operation when
// the opcode or the arguments do not parse; only "FUSE(u) ino n" is left.
TEST(LlRequest, test_display_request_without_operation) {
    std::uint8_t packet[64];
    std::memcpy(packet, MKNOD_REQUEST, sizeof(packet));
    const std::uint32_t opcode = 7;
    std::memcpy(packet + 4, &opcode, sizeof(opcode));
    auto parsed = ovl::fuse::ll::any_request_from(bytes(packet, sizeof(packet)));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(format(*parsed), "FUSE(16045690984229367821) ino 0x1122334455667788");
}

// `{:#05o}` and `{:#x}` are the minimum-width, prefix-carrying forms: "%05o" is not a
// truncation and the prefix counts towards the width. The values below are the ones
// tools/fmt_oracle.rs measures; they are reached through an operation because the
// formatters are request_b.cpp's own (ll/request.hpp leaves them to that file).
TEST(LlRequest, test_mode_and_hex_formats) {
    {
        fuse_create_in a{};
        a.mode = 0x8000; // 0o100000: wider than the minimum width of five
        const Operation op = Operation{
            OperationPayload{std::in_place_type<Create>, Create{a, std::string_view("f")}}};
        EXPECT_EQ(op.format(), "CREATE name \"f\", mode 0o100000, flags 0x0");
    }
    {
        fuse_access_in a{};
        a.mask = -1; // as u32: 0o37777777777, and as hex 0xffffffff
        const Operation op = Operation{OperationPayload{std::in_place_type<Access>, Access{a}}};
        EXPECT_EQ(op.format(), "ACCESS mask 0o37777777777");
    }
    {
        fuse_open_in a{};
        a.flags = -1;
        const Operation op = Operation{OperationPayload{std::in_place_type<Open>, Open{a}}};
        EXPECT_EQ(op.format(), "OPEN flags 0xffffffff");
    }
    {
        // InitFlags is 64 bits: the high half prints as 0x8000000000000001.
        fuse_init_in a{};
        a.major = 7;
        a.minor = 40;
        a.flags = 0x80000001u;
        a.flags2 = 0x80000000u; // FUSE_INIT_EXT is bit 30 of flags, set below
        a.flags |= 1u << 30;
        fuse_in_header h{};
        const Operation op = Operation{OperationPayload{std::in_place_type<Init>, Init{h, a}}};
        // capabilities = flags | flags2 << 32 = 0x80000001 | 0x40000000 | 0x80000000 << 32
        EXPECT_EQ(op.format(),
                  "INIT kernel ABI 7.40, capabilities 0x80000000c0000001, max readahead 0");
    }
}

// Init::reply is fuser's INIT payload (ll/request.rs 998-1032). With no kernel
// capabilities, `requested | FUSE_INIT_EXT` intersected with them is empty, and the
// sizes are KernelConfig's defaults.
TEST(LlRequest, test_init_reply) {
    fuse_in_header header{};
    fuse_init_in arg{};
    arg.major = 7;
    arg.minor = 40;
    arg.max_readahead = 4096;
    ovl::fuse::ll::Init init{header, arg};

    KernelConfig config{InitFlags{}, 4096, Version{7, 40}};
    const ovl::fuse::ll::ResponseData reply = init.reply(config);
    ASSERT_EQ(reply.payload_len(), sizeof(fuse_init_out));
    fuse_init_out out{};
    std::memcpy(&out, reply.buf().bytes().data(), sizeof(out));
    EXPECT_EQ(out.major, 7u);
    EXPECT_EQ(out.minor, 40u);
    EXPECT_EQ(out.max_readahead, 4096u);
    EXPECT_EQ(out.flags, 0u);
    EXPECT_EQ(out.flags2, 0u);
    EXPECT_EQ(out.max_background, 16u);
    EXPECT_EQ(out.congestion_threshold, 12u); // 3/4 of max_background
    EXPECT_EQ(out.max_write, 16u * 1024 * 1024);
    EXPECT_EQ(out.time_gran, 1u);
    EXPECT_EQ(out.max_pages, 4096u);    // ((16 MiB - 1) / 4096) + 1
    EXPECT_EQ(out.max_stack_depth, 0u); // no FUSE_PASSTHROUGH
}

// fuser: the reply shrinks to the sizes older kernels expect (FUSE_COMPAT_INIT_OUT_SIZE
// for ABI < 7.5, FUSE_COMPAT_22_INIT_OUT_SIZE for ABI < 7.23).
TEST(LlRequest, test_init_reply_truncated) {
    KernelConfig config{InitFlags{}, 4096, Version{7, 40}};
    fuse_in_header header{};

    fuse_init_in arg4{};
    arg4.major = 7;
    arg4.minor = 4;
    const ovl::fuse::ll::Init init4{header, arg4};
    EXPECT_EQ(init4.reply(config).payload_len(), 8u); // FUSE_COMPAT_INIT_OUT_SIZE

    fuse_init_in arg22{};
    arg22.major = 7;
    arg22.minor = 22;
    const ovl::fuse::ll::Init init22{header, arg22};
    EXPECT_EQ(init22.reply(config).payload_len(), 24u); // FUSE_COMPAT_22_INIT_OUT_SIZE

    fuse_init_in arg23{};
    arg23.major = 7;
    arg23.minor = 23;
    const ovl::fuse::ll::Init init23{header, arg23};
    EXPECT_EQ(init23.reply(config).payload_len(), sizeof(fuse_init_out));
}

// reply_version_only replies with the version and nothing else, always at full size.
TEST(LlRequest, test_reply_version_only) {
    fuse_in_header header{};
    fuse_init_in arg{};
    arg.major = 99;
    arg.minor = 99;
    const ovl::fuse::ll::ResponseData reply = ovl::fuse::ll::Init{header, arg}.reply_version_only();
    ASSERT_EQ(reply.payload_len(), sizeof(fuse_init_out));
    fuse_init_out out{};
    std::memcpy(&out, reply.buf().bytes().data(), sizeof(out));
    EXPECT_EQ(out.major, 7u);
    EXPECT_EQ(out.minor, 40u);
    EXPECT_EQ(out.max_readahead, 0u);
    EXPECT_EQ(out.flags, 0u);
    EXPECT_EQ(out.max_write, 0u);
}
