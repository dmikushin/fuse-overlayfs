// Port of the #[cfg(test)] module of src/config.rs: the same tests, the same
// names, the same assertions. The last test pins the argv-order behaviour of
// --help/-V for the C++ contract (config.rs exits the process there).

#include "config.hpp"

#include <gtest/gtest.h>

#include <string>
#include <variant>
#include <vector>

namespace {

using ovl::HelpRequest;
using ovl::parse_args;
using ovl::parse_lowerdir;
using ovl::parse_plugin_path;
using ovl::ParseMessage;
using ovl::split_options;
using ovl::VersionRequest;

std::vector<std::string> strs(std::initializer_list<const char *> l) {
    std::vector<std::string> v;
    for (const char *s : l) {
        v.emplace_back(s);
    }
    return v;
}

/// The text of a failed parse, for an ASSERT message (help/version carry none).
std::string exit_text(const std::variant<ParseMessage, HelpRequest, VersionRequest> &e) {
    if (const auto *m = std::get_if<ParseMessage>(&e)) {
        return m->message;
    }
    return std::holds_alternative<HelpRequest>(e) ? "help" : "version";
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
    ASSERT_TRUE(config.has_value()) << exit_text(config.error());
    ASSERT_EQ(config->lowerdir, std::optional<std::string>("/lower"));
    ASSERT_EQ(config->upperdir, std::optional<std::string>("/upper"));
    ASSERT_EQ(config->workdir, std::optional<std::string>("/work"));
    ASSERT_EQ(config->mountpoint, std::optional<std::string>("/mnt"));
}

TEST(Config, test_parse_args_auto_unmount) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "auto_unmount,lowerdir=/a", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << exit_text(config.error());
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
    ASSERT_TRUE(config.has_value()) << exit_text(config.error());
    ASSERT_EQ(config->nfs_filehandles, 1);
}

TEST(Config, test_parse_args_volatile) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "volatile,lowerdir=/a", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << exit_text(config.error());
    ASSERT_TRUE(config->volatile_mode);
    ASSERT_FALSE(config->fsync);
}

TEST(Config, test_parse_args_multiple_o) {
    const std::vector<std::string> args =
        strs({"fuse-overlayfs", "-o", "lowerdir=/lower", "-o", "upperdir=/upper", "/mnt"});
    const auto config = parse_args(args);
    ASSERT_TRUE(config.has_value()) << exit_text(config.error());
    ASSERT_EQ(config->lowerdir, std::optional<std::string>("/lower"));
    ASSERT_EQ(config->upperdir, std::optional<std::string>("/upper"));
}

/// The argv-order cases of config.rs 243-251, each measured against the Rust
/// oracle binary: the flag acts at its own position in the single loop, so an
/// element that fails before it wins, and elements before it are parsed.
TEST(Config, help_version_position) {
    const auto v = parse_args(strs({"fuse-overlayfs", "-V"}));
    ASSERT_FALSE(v.has_value());
    ASSERT_TRUE(std::holds_alternative<VersionRequest>(v.error()));

    const auto h = parse_args(strs({"fuse-overlayfs", "--help"}));
    ASSERT_FALSE(h.has_value());
    ASSERT_TRUE(std::holds_alternative<HelpRequest>(h.error()));

    // -V -V -oupperdir=/u,threads= : the first -V exits before the bad option.
    const auto vv = parse_args(strs({"fuse-overlayfs", "-V", "-V", "-oupperdir=/u,threads="}));
    ASSERT_FALSE(vv.has_value());
    ASSERT_TRUE(std::holds_alternative<VersionRequest>(vv.error()));

    // --help --help -o : help exits before the missing -o argument.
    const auto hh = parse_args(strs({"fuse-overlayfs", "--help", "--help", "-o"}));
    ASSERT_FALSE(hh.has_value());
    ASSERT_TRUE(std::holds_alternative<HelpRequest>(hh.error()));

    // -o nosuch --version : the error comes first and wins.
    const auto e = parse_args(strs({"fuse-overlayfs", "-o", "nosuch", "--version"}));
    ASSERT_FALSE(e.has_value());
    ASSERT_TRUE(std::holds_alternative<ParseMessage>(e.error()));
    ASSERT_EQ(std::get<ParseMessage>(e.error()).message, "unknown option: nosuch");

    // -f --version : -f is parsed, then the version is requested.
    const auto f = parse_args(strs({"fuse-overlayfs", "-f", "--version"}));
    ASSERT_FALSE(f.has_value());
    ASSERT_TRUE(std::holds_alternative<VersionRequest>(f.error()));

    // -o timeout=abc --version : the timeout fails first.
    const auto t = parse_args(strs({"fuse-overlayfs", "-o", "timeout=abc", "--version"}));
    ASSERT_FALSE(t.has_value());
    ASSERT_TRUE(std::holds_alternative<ParseMessage>(t.error()));
    ASSERT_EQ(std::get<ParseMessage>(t.error()).message, "invalid timeout value: abc");
}
