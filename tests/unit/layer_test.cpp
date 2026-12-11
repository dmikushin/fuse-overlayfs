// SPDX-License-Identifier: GPL-2.0-or-later
//
// Behavioural tests of src/layer.cpp. layer.rs has no #[test], so these exist
// because init_layers' branches (upper present, plugin layers skipped, xino=on
// rejection, error texts main prints) are otherwise only reached through the
// daemon. They build real layer directories under /dev/shm and open them
// through copyup's DirectAccess.

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "layer.hpp"

namespace {

class TempDir {
public:
    TempDir() {
        std::string tmpl = "/dev/shm/ovl-layer-XXXXXX";
        if (::mkdtemp(tmpl.data()) == nullptr) {
            throw std::runtime_error("mkdtemp failed");
        }
        path_ = tmpl;
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;

    const std::string &path() const { return path_; }
    std::string child(const std::string &name) const {
        std::filesystem::create_directories(path_ + "/" + name);
        return path_ + "/" + name;
    }

private:
    std::string path_;
};

} // namespace

TEST(Layer, test_init_layers_builds_upper_first_then_lowers) {
    TempDir dir;
    const std::string upper = dir.child("upper");
    const std::string lower1 = dir.child("lower1");
    const std::string lower2 = dir.child("lower2");
    const std::string lowerdir = lower1 + ":" + lower2;

    const auto layers = ovl::layer::init_layers(lowerdir, std::string_view(upper), 0, 0);
    ASSERT_TRUE(layers.has_value()) << layers.error();
    ASSERT_EQ(layers->size(), 3u);
    // Rust: the upper layer is pushed first, then the lowers in order, so
    // index 0 is the writable layer.
    EXPECT_FALSE((*layers)[0].low);
    EXPECT_TRUE((*layers)[1].low);
    EXPECT_TRUE((*layers)[2].low);
    for (const ovl::OvlLayer &layer : *layers) {
        EXPECT_GE(layer.root_fd(), 0);
        // Everything lives on the one tmpfs, so inode passthrough is allowed.
        EXPECT_EQ(layer.st_dev(), (*layers)[0].st_dev());
    }
    EXPECT_TRUE(ovl::layer::all_same_device(*layers));
}

TEST(Layer, test_init_layers_without_upper_has_only_lowers) {
    TempDir dir;
    const std::string lower = dir.child("lower");

    const auto layers = ovl::layer::init_layers(lower, std::nullopt, 0, 0);
    ASSERT_TRUE(layers.has_value()) << layers.error();
    ASSERT_EQ(layers->size(), 1u);
    EXPECT_TRUE((*layers)[0].low);
}

TEST(Layer, test_init_layers_error_texts) {
    TempDir dir;
    const std::string lower = dir.child("lower");

    // Rust: format!("failed to load lower layer {}: {}", dir, e), where e is
    // FsError's Display, so the errno text is part of the message main prints.
    const auto missing_lower = ovl::layer::init_layers(dir.path() + "/nope", std::nullopt, 0, 0);
    ASSERT_FALSE(missing_lower.has_value());
    EXPECT_EQ(missing_lower.error(), "failed to load lower layer " + dir.path() +
                                         "/nope: No such file or directory (os error 2)");

    const auto missing_upper =
        ovl::layer::init_layers(lower, std::string_view(dir.path() + "/nope"), 0, 0);
    ASSERT_FALSE(missing_upper.has_value());
    EXPECT_EQ(missing_upper.error(), "failed to load upper layer " + dir.path() +
                                         "/nope: No such file or directory (os error 2)");

    // Rust: "no layers specified", reached when lowerdir parses to nothing.
    const auto none = ovl::layer::init_layers("", std::nullopt, 0, 0);
    ASSERT_FALSE(none.has_value());
    EXPECT_EQ(none.error(), "no layers specified");
}

TEST(Layer, test_init_layers_skips_plugin_layers) {
    TempDir dir;
    const std::string lower = dir.child("lower");

    // Rust: a plugin layer is warned about and skipped, never an error, so a
    // lowerdir that is only a plugin yields "no layers specified".
    const auto only_plugin = ovl::layer::init_layers("//plugin/opaque/path", std::nullopt, 0, 0);
    ASSERT_FALSE(only_plugin.has_value());
    EXPECT_EQ(only_plugin.error(), "no layers specified");

    // Mixed: the real directory survives.
    const std::string mixed = "//plugin/opaque/path:" + lower;
    const auto layers = ovl::layer::init_layers(mixed, std::nullopt, 0, 0);
    ASSERT_TRUE(layers.has_value()) << layers.error();
    ASSERT_EQ(layers->size(), 1u);
    EXPECT_TRUE((*layers)[0].low);
}

TEST(Layer, test_init_layers_rejects_xino_on_without_nfs_filehandles) {
    TempDir dir;
    const std::string upper = dir.child("upper");
    const std::string lower = dir.child("lower");

    // Rust: nfs_filehandles_config == 2 requires every layer to report NFS file
    // handle support. Whether tmpfs does depends on the kernel, so the test
    // asserts whichever side this host is on -- the layer is accepted, or the
    // exact Rust message comes back.
    const auto result = ovl::layer::init_layers(lower, std::string_view(upper), 2, 0);
    if (result.has_value()) {
        ASSERT_EQ(result->size(), 2u);
        EXPECT_FALSE((*result)[0].low);
    } else {
        EXPECT_EQ(result.error(), "xino=on requires NFS file handle support on all layers");
    }
}

TEST(Layer, test_all_same_device_of_empty_is_true) {
    // Rust: an empty slice returns true.
    EXPECT_TRUE(ovl::layer::all_same_device({}));
}
