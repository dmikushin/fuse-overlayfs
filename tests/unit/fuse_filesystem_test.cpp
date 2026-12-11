// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser lib.rs: KernelConfig (lib.rs 208-392) and the default INIT flags
// (lib.rs 106-126). fuser has no #[test] for this file, so the cases are the
// ones the libfuse3 adapter asserted in tests/unit/fuse_adapter_test.cpp
// (`kernel_config_negotiation`), kept with the same assertions, plus the
// arithmetic and error values that INIT reply depends on.

#include <gtest/gtest.h>

#include <cstdint>

#include "fuse/filesystem.hpp"

namespace {

using namespace ovl::fuse;

// fuser lib.rs 120-126: INIT_FLAGS is ASYNC_READ|BIG_WRITES, plus MAX_PAGES
// when the kernel offers it.
TEST(FuseFilesystem, default_init_flags) {
    const KernelConfig without_max_pages(InitFlags::FUSE_DONT_MASK_, 131072, Version{7, 38});
    EXPECT_TRUE(without_max_pages.requested().contains(InitFlags::FUSE_ASYNC_READ_));
    EXPECT_TRUE(without_max_pages.requested().contains(InitFlags::FUSE_BIG_WRITES_));
    EXPECT_FALSE(without_max_pages.requested().contains(InitFlags::FUSE_MAX_PAGES_));

    const KernelConfig with_max_pages(InitFlags::FUSE_MAX_PAGES_, 131072, Version{7, 38});
    EXPECT_TRUE(with_max_pages.requested().contains(InitFlags::FUSE_MAX_PAGES_));
}

// fuser lib.rs 224-239: the constructor's defaults.
TEST(FuseFilesystem, kernel_config_defaults) {
    const KernelConfig cfg(InitFlags{}, 131072, Version{7, 40});
    EXPECT_EQ(cfg.max_readahead(), 131072u);
    EXPECT_EQ(cfg.max_write(), 16u * 1024u * 1024u); // MAX_WRITE_SIZE (session.rs 54)
    EXPECT_EQ(cfg.max_background(), 16u);
    EXPECT_EQ(cfg.max_stack_depth(), 0u);
    EXPECT_EQ(cfg.time_gran(), Duration(1));    // 1ns means nano-second granularity
    EXPECT_EQ(cfg.congestion_threshold(), 12u); // 3/4 of 16 (lib.rs 381-387)
    EXPECT_EQ(cfg.kernel_abi().major_, 7u);
    EXPECT_EQ(cfg.kernel_abi().minor_, 40u);
}

// fuser lib.rs 268-293: the granularity is a power of ten, at most one second.
TEST(FuseFilesystem, set_time_granularity) {
    KernelConfig cfg(InitFlags{}, 0, Version{7, 40});
    EXPECT_EQ(cfg.set_time_granularity(Duration(1)).value(), Duration(1));
    EXPECT_EQ(cfg.set_time_granularity(Duration(1000000)).value(), Duration(1));
    EXPECT_EQ(cfg.set_time_granularity(Duration(1000000)).value(), Duration(1000000));
    EXPECT_EQ(cfg.set_time_granularity(Duration(0)).error(), Duration(1));
    EXPECT_EQ(cfg.set_time_granularity(Duration(3)).error(), Duration(1));
    EXPECT_EQ(cfg.set_time_granularity(Duration(1000000001LL)).error(), Duration(1000000000LL));
}

// fuser lib.rs 295-327: max_write and max_readahead caps.
TEST(FuseFilesystem, set_max_write_and_readahead) {
    KernelConfig cfg(InitFlags{}, 131072, Version{7, 40});
    EXPECT_EQ(cfg.set_max_write(0).error(), 1u);
    EXPECT_EQ(cfg.set_max_write(32u * 1024u * 1024u).error(), 16u * 1024u * 1024u);
    EXPECT_EQ(cfg.set_max_write(65536).value(), 16u * 1024u * 1024u);
    EXPECT_EQ(cfg.max_write(), 65536u);
    EXPECT_EQ(cfg.set_max_readahead(0).error(), 1u);
    EXPECT_EQ(cfg.set_max_readahead(131072u * 2u).error(), 131072u);
    EXPECT_EQ(cfg.set_max_readahead(4096).value(), 131072u);
}

// fuser lib.rs 329-350: capabilities() masks FUSE_INIT_EXT, add_capabilities
// reports the bits the kernel does not support.
TEST(FuseFilesystem, capabilities_and_add_capabilities) {
    KernelConfig cfg(InitFlags::FUSE_INIT_EXT_ | InitFlags::FUSE_POSIX_ACL_, 0, Version{7, 40});
    EXPECT_FALSE(cfg.capabilities().contains(InitFlags::FUSE_INIT_EXT_));
    EXPECT_TRUE(cfg.capabilities().contains(InitFlags::FUSE_POSIX_ACL_));

    const auto refused =
        cfg.add_capabilities(InitFlags::FUSE_POSIX_ACL_ | InitFlags::FUSE_DONT_MASK_);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().bits(), InitFlags::FUSE_DONT_MASK_.bits());
    EXPECT_TRUE(cfg.add_capabilities(InitFlags::FUSE_POSIX_ACL_).has_value());
    EXPECT_TRUE(cfg.requested().contains(InitFlags::FUSE_POSIX_ACL_));
}

// fuser lib.rs 352-379: the background-request knobs.
TEST(FuseFilesystem, max_background_and_congestion_threshold) {
    KernelConfig cfg(InitFlags{}, 0, Version{7, 40});
    EXPECT_EQ(cfg.set_max_background(0).error(), 1u);
    EXPECT_EQ(cfg.set_max_background(64).value(), 16u);
    EXPECT_EQ(cfg.congestion_threshold(), 48u); // 3/4 of 64
    EXPECT_EQ(cfg.set_congestion_threshold(0).error(), 1u);
    EXPECT_EQ(cfg.set_congestion_threshold(100).value(), 48u);
    EXPECT_EQ(cfg.congestion_threshold(), 64u); // min(100, 64)
}

// fuser lib.rs 255-266: the kernel's hard maximum stacking depth is 2.
TEST(FuseFilesystem, set_max_stack_depth) {
    KernelConfig cfg(InitFlags{}, 0, Version{7, 40});
    EXPECT_EQ(cfg.set_max_stack_depth(2).value(), 0u);
    EXPECT_EQ(cfg.set_max_stack_depth(3).error(), 2u);
    EXPECT_EQ(cfg.max_stack_depth(), 2u);
    EXPECT_EQ(cfg.set_max_stack_depth(1).value(), 2u);
}

// fuser lib.rs 389-391: max_pages = (max(max_write, max_readahead) - 1) /
// page size + 1, which is 4096 for fuser's 16 MiB max_write on 4 KiB pages
// (the INIT reply value the port must reproduce, FINDINGS.md).
TEST(FuseFilesystem, max_pages_follows_max_write) {
    KernelConfig cfg(InitFlags{}, 131072, Version{7, 40});
    EXPECT_EQ(cfg.max_pages(), 4096u);
    EXPECT_EQ(cfg.set_max_write(16u * 1024u * 1024u).value(), 16u * 1024u * 1024u);
    EXPECT_EQ(cfg.max_pages(), 4096u);
}

// fuser forget_one.rs: ForgetOne overlays fuse_forget_one, which is two u64s
// (abi::fuse_forget_one), so dispatch can reinterpret the kernel's array.
TEST(FuseFilesystem, forget_one_overlays_the_kernel_struct) {
    static_assert(sizeof(ForgetOne) == 2 * sizeof(uint64_t),
                  "ForgetOne must be two u64s (fuse_forget_one)");
    ll::fuse_forget_one inner{};
    inner.nodeid = 42;
    inner.nlookup = 7;
    const ForgetOne one = ForgetOne::slice_from_inner(&inner)[0];
    EXPECT_EQ(static_cast<uint64_t>(one.nodeid()), 42u);
    EXPECT_EQ(one.nlookup(), 7u);
}

} // namespace
