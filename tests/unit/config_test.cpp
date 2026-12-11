// Port of the #[cfg(test)] module of src/config.rs: the same tests, the same
// names, the same assertions.

#include "config.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using ovl::parse_args;
using ovl::parse_lowerdir;
using ovl::parse_plugin_path;
using ovl::split_options;

std::vector<std::string> strs(std::initializer_list<const char *> l) {
    std::vector<std::string> v;
    for (const char *s : l) {
        v.emplace_back(s);
    }
    return v;
}

} // namespace

TEST(Config, test_parse_lowerdir_simple) {
    const std::vector<std::string> dirs = parse_lowerdir("/a:/b:/c");
    ASSERT_EQ(dirs, (std::vector<std::string>{"/a", "/b", "/c"}));
}

TEST(Config, test_parse_lowerdir_escaped_colon) {
    const std::vector<std::string> dirs = parse_lowerdir("/a\\:b:/c");
    ASSERT_EQ(dirs, (std::vector<std::string>{"/a:b", "/c"}));
}

TEST(Config, test_parse_lowerdir_plugin) {
    const std::vector<std::string> dirs = parse_lowerdir("//test//ext2:/lower");
    ASSERT_EQ(dirs, (std::vector<std::string>{"//test//ext2", "/lower"}));
}

TEST(Config, test_parse_plugin_path) {
    const auto a = parse_plugin_path("//test//ext2");
    ASSERT_TRUE(a.has_value());
    ASSERT_EQ(a->first, "test");
    ASSERT_EQ(a->second, "ext2");
    ASSERT_FALSE(parse_plugin_path("/normal/path").has_value());
}

TEST(Config, test_split_options) {
    const std::vector<std::string> opts = split_options("lowerdir=/a:/b,upperdir=/c,debug");
    ASSERT_EQ(opts, (std::vector<std::string>{"lowerdir=/a:/b", "upperdir=/c", "debug"}));
}

TEST(Config, test_parse_args_basic) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "lowerdir=/lower,upperdir=/upper,workdir=/work", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << config.error();
    ASSERT_EQ(config->lowerdir, std::optional<std::string>("/lower"));
    ASSERT_EQ(config->upperdir, std::optional<std::string>("/upper"));
    ASSERT_EQ(config->workdir, std::optional<std::string>("/work"));
    ASSERT_EQ(config->mountpoint, std::optional<std::string>("/mnt"));
}

TEST(Config, test_parse_args_auto_unmount) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "auto_unmount,lowerdir=/a", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << config.error();
    bool found = false;
    for (const auto &opt : config->fuse_options) {
        if (opt == "auto_unmount") {
            found = true;
        }
    }
    ASSERT_TRUE(found);
}

TEST(Config, test_parse_args_xino) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "xino=auto,lowerdir=/a", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << config.error();
    ASSERT_EQ(config->nfs_filehandles, 1);
}

TEST(Config, test_parse_args_volatile) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "volatile,lowerdir=/a", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << config.error();
    ASSERT_TRUE(config->volatile_mode);
    ASSERT_FALSE(config->fsync);
}

TEST(Config, test_parse_args_multiple_o) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "lowerdir=/lower", "-o", "upperdir=/upper", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << config.error();
    ASSERT_EQ(config->lowerdir, std::optional<std::string>("/lower"));
    ASSERT_EQ(config->upperdir, std::optional<std::string>("/upper"));
}
