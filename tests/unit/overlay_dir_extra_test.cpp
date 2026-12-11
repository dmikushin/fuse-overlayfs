// SPDX-License-Identifier: GPL-2.0-or-later
//
// Behavioural tests for src/overlay/dir.cpp that the Rust unit tests do not
// cover: the layer scan, the whiteout bookkeeping, the opaque cut-off, the
// lazy lookup and hide_node. They build real upper/lower/workdir trees on
// disk and drive OverlayInner directly -- no FUSE mount, no xattrs (the
// opaque marker is the .wh..wh..opq sentinel file), so they run anywhere a
// writable TMPDIR exists.
//
// The Rust range had no #[test] for these functions; their Rust oracle is the
// code itself (src/overlay.rs 1697-2510) and the tests/*.sh parity suite.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "config.hpp"
#include "direct.hpp"
#include "layer.hpp"
#include "node.hpp"
#include "overlay.hpp"
#include "sys/stdfs.hpp"

namespace ovl {
namespace {

// A throwaway upper+lower+workdir tree in TMPDIR.
class Tree {
public:
    Tree() {
        char tmpl[] = "/tmp/ovl-dirtest-XXXXXX";
        char *made = ::mkdtemp(tmpl);
        EXPECT_NE(made, nullptr) << "mkdtemp failed";
        base_ = made != nullptr ? made : "";
        if (base_.empty())
            return;
        lower_ = base_ + "/lower";
        upper_ = base_ + "/upper";
        workdir_ = base_ + "/workdir";
        mkdir_p(lower_);
        mkdir_p(upper_);
        mkdir_p(workdir_);
    }

    ~Tree() {
        if (base_.empty())
            return;
        if (auto r = sys::stdfs::remove_dir_all(base_); !r) {
            ADD_FAILURE() << "remove_dir_all(" << base_ << ") failed: errno " << r.error();
        }
    }

    Tree(const Tree &) = delete;
    Tree &operator=(const Tree &) = delete;

    void mkfile(const std::string &path, const char *data = "x") const {
        FILE *f = std::fopen(path.c_str(), "w");
        ASSERT_NE(f, nullptr) << path;
        std::fputs(data, f);
        std::fclose(f);
    }

    void mkdir_p(const std::string &path) const {
        if (::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
            ADD_FAILURE() << "mkdir " << path << ": " << std::strerror(errno);
        }
    }

    static bool exists(const std::string &path) {
        struct stat st;
        return ::lstat(path.c_str(), &st) == 0;
    }

    const std::string &lower() const { return lower_; }
    const std::string &upper() const { return upper_; }
    const std::string &workdir() const { return workdir_; }

private:
    std::string base_;
    std::string lower_;
    std::string upper_;
    std::string workdir_;
};

// One layer set: upper writable first, lower read-only second.
struct Inner {
    OverlayInner inner;
    OverlayConfig config{};
    NodeId root_id;
    int workdir_fd = -1;

    bool init(const Tree &tree, bool with_upper = true) {
        if (with_upper) {
            auto ds = std::make_unique<DirectAccess>();
            if (auto r = ds->load_data_source(tree.upper()); !r) {
                return false;
            }
            inner.layers.push_back(OvlLayer::from_datasource(std::move(ds), false));
        }
        auto ds = std::make_unique<DirectAccess>();
        if (auto r = ds->load_data_source(tree.lower()); !r) {
            return false;
        }
        inner.layers.push_back(OvlLayer::from_datasource(std::move(ds), true));

        root_id = inner.nodes.insert(OvlNode(std::string(""), 0, 0, 0, true));
        inner.root_id = root_id;
        workdir_fd = ::open(tree.workdir().c_str(), O_RDONLY | O_DIRECTORY);
        inner.workdir_fd = workdir_fd;
        inner.ino_passthrough = false;
        inner.wd_counter = 1;
        inner.can_mknod = false; // the create_whiteout(.wh.<name>) path
        inner.sync_copyup = false;
        return workdir_fd >= 0;
    }

    ~Inner() {
        if (workdir_fd >= 0)
            ::close(workdir_fd);
    }

    std::vector<std::string> children(NodeId id) const {
        std::vector<std::string> out;
        const OvlNode *n = inner.nodes.get(id);
        if (n == nullptr || !n->children())
            return out;
        for (const auto &[name, child_id] : *n->children()) {
            const OvlNode *c = inner.nodes.get(child_id);
            out.push_back(name + (c != nullptr && c->is_dir() ? "/" : ""));
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    std::optional<NodeId> child(NodeId parent, std::string_view name) const {
        const OvlNode *p = inner.nodes.get(parent);
        return p != nullptr ? p->get_child(name) : std::nullopt;
    }
};

// Root merges both layers; .wh.b hides b; the .wh. entry itself is not listed.
TEST(OverlayDirExtra, load_merges_layers_and_honours_whiteouts) {
    Tree tree;
    tree.mkfile(tree.lower() + "/a");
    tree.mkfile(tree.lower() + "/b");
    tree.mkdir_p(tree.lower() + "/sub");
    tree.mkfile(tree.upper() + "/a");
    tree.mkfile(tree.upper() + "/.wh.b");

    Inner h;
    ASSERT_TRUE(h.init(tree));
    ASSERT_EQ(h.inner.dir_last_layer(h.root_id), std::optional<size_t>(1));

    h.inner.load_dir_entries(h.root_id, ".", h.config);

    EXPECT_EQ(h.children(h.root_id), std::vector<std::string>({"a", "sub/"}));
    const OvlNode *root = h.inner.nodes.get(h.root_id);
    ASSERT_NE(root, nullptr);
    EXPECT_TRUE(root->is_whiteout("b"));
    EXPECT_FALSE(root->is_whiteout("a"));

    const std::optional<NodeId> a = h.child(h.root_id, "a");
    const std::optional<NodeId> sub = h.child(h.root_id, "sub");
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(sub.has_value());
    EXPECT_EQ(h.inner.nodes.get(*a)->layer_idx, 0u);
    EXPECT_EQ(h.inner.nodes.get(*a)->last_layer_idx, 1u);
    EXPECT_EQ(h.inner.nodes.get(*sub)->layer_idx, 1u);
    // may_passthrough keys on last_layer_idx: a exists in both layers.
    EXPECT_FALSE(h.inner.may_passthrough(*a));
    EXPECT_NE(h.inner.upper_layer(), std::nullopt);
}

// An opaque upper directory hides the lower one: the layer scan stops at 0.
TEST(OverlayDirExtra, load_stops_at_an_opaque_directory) {
    Tree tree;
    tree.mkdir_p(tree.lower() + "/opq");
    tree.mkfile(tree.lower() + "/opq/z");
    tree.mkdir_p(tree.upper() + "/opq");
    tree.mkfile(tree.upper() + "/opq/q");
    tree.mkfile(tree.upper() + "/opq/.wh..wh..opq"); // opaque sentinel

    Inner h;
    ASSERT_TRUE(h.init(tree));
    h.inner.load_dir_entries(h.root_id, ".", h.config);
    const std::optional<NodeId> opq = h.child(h.root_id, "opq");
    ASSERT_TRUE(opq.has_value());

    h.inner.load_dir_entries(*opq, "opq", h.config);
    EXPECT_EQ(h.children(*opq), std::vector<std::string>({"q"}))
        << "opaque upper opq must hide lower opq/z";
    EXPECT_EQ(h.inner.dir_last_layer(*opq), std::optional<size_t>(0));
}

// "." then ".." then the children sorted by name.
TEST(OverlayDirExtra, build_dir_entries_order) {
    Tree tree;
    tree.mkfile(tree.lower() + "/b");
    tree.mkdir_p(tree.lower() + "/sub");
    tree.mkfile(tree.upper() + "/a");

    Inner h;
    ASSERT_TRUE(h.init(tree));
    const std::vector<DirEntry> entries = h.inner.build_dir_entries(h.root_id, h.config);
    ASSERT_EQ(entries.size(), 5u); // "." ".." a b sub
    EXPECT_EQ(entries[0].name, ".");
    EXPECT_EQ(entries[1].name, "..");
    EXPECT_EQ(entries[2].name, "a");
    EXPECT_EQ(entries[3].name, "b");
    EXPECT_EQ(entries[4].name, "sub");
    EXPECT_EQ(entries[0].node_id, std::optional<NodeId>(h.root_id));
    EXPECT_EQ(entries[0].mode, static_cast<uint32_t>(S_IFDIR));
}

// A directory that was never loaded answers a single-name lookup lazily, and
// the whiteout it finds is recorded.
TEST(OverlayDirExtra, lazy_lookup_finds_and_whiteouts) {
    Tree tree;
    tree.mkdir_p(tree.lower() + "/sub");
    tree.mkfile(tree.lower() + "/b");
    tree.mkfile(tree.upper() + "/.wh.b");

    Inner h;
    ASSERT_TRUE(h.init(tree));

    const std::optional<NodeId> sub = h.inner.do_lookup_file(1, std::string_view("sub"), h.config);
    ASSERT_TRUE(sub.has_value());
    const OvlNode *sub_node = h.inner.nodes.get(*sub);
    ASSERT_NE(sub_node, nullptr);
    EXPECT_TRUE(sub_node->is_dir());
    EXPECT_EQ(sub_node->layer_idx, 1u);
    EXPECT_EQ(h.inner.dir_last_layer(*sub), std::optional<size_t>(1));

    EXPECT_FALSE(h.inner.do_lookup_file(1, std::string_view("b"), h.config).has_value());
    const OvlNode *root = h.inner.nodes.get(h.root_id);
    ASSERT_NE(root, nullptr);
    EXPECT_TRUE(root->is_whiteout("b"));
}

// hide_node: the file leaves the tree, lands in the workdir under the next
// counter value, gets a .wh.<name> whiteout (can_mknod=false path) and the
// parent is marked unloaded. An upper-only entry under the merging root still
// needs that whiteout (commit 32845f4).
TEST(OverlayDirExtra, hide_node_file_and_directory) {
    Tree tree;
    tree.mkfile(tree.lower() + "/u1");
    tree.mkfile(tree.upper() + "/u1");
    tree.mkdir_p(tree.upper() + "/d1");
    tree.mkfile(tree.upper() + "/d1/inner");

    Inner h;
    ASSERT_TRUE(h.init(tree));
    h.inner.load_dir_entries(h.root_id, ".", h.config);
    const std::optional<NodeId> u1 = h.child(h.root_id, "u1");
    const std::optional<NodeId> d1 = h.child(h.root_id, "d1");
    ASSERT_TRUE(u1.has_value());
    ASSERT_TRUE(d1.has_value());

    ASSERT_TRUE(h.inner.hide_node(*u1, true).has_value());
    const OvlNode *u1_after = h.inner.nodes.get(*u1);
    ASSERT_NE(u1_after, nullptr);
    EXPECT_TRUE(u1_after->hidden);
    EXPECT_TRUE(u1_after->do_unlink);
    EXPECT_FALSE(u1_after->parent.has_value());
    EXPECT_EQ(u1_after->hidden_path, std::optional<std::string>("1"));
    EXPECT_FALSE(Tree::exists(tree.upper() + "/u1"));
    EXPECT_TRUE(Tree::exists(tree.workdir() + "/1"));
    EXPECT_TRUE(Tree::exists(tree.upper() + "/.wh.u1"));
    EXPECT_EQ(h.inner.wd_counter, 2u);
    EXPECT_FALSE(h.inner.nodes.get(h.root_id)->is_loaded());

    ASSERT_TRUE(h.inner.hide_node(*d1, true).has_value());
    const OvlNode *d1_after = h.inner.nodes.get(*d1);
    ASSERT_NE(d1_after, nullptr);
    EXPECT_TRUE(d1_after->do_rmdir);
    EXPECT_EQ(d1_after->hidden_path, std::optional<std::string>("2"));
    EXPECT_FALSE(Tree::exists(tree.upper() + "/d1"));
    EXPECT_TRUE(Tree::exists(tree.workdir() + "/2"));
    // d1 is upper-only, but its parent is the root, which merges layer 1.
    EXPECT_TRUE(Tree::exists(tree.upper() + "/.wh.d1"));

    // unlink_src=false: bookkeeping only, nothing is renamed.
    NodeId loose = h.inner.nodes.insert(OvlNode(std::string("loose"), 0, 4242, 1, false));
    h.inner.nodes.get_mut(loose)->parent = h.root_id;
    ASSERT_TRUE(h.inner.hide_node(loose, false).has_value());
    const OvlNode *loose_after = h.inner.nodes.get(loose);
    ASSERT_NE(loose_after, nullptr);
    EXPECT_TRUE(loose_after->hidden);
    EXPECT_EQ(loose_after->hidden_path, std::optional<std::string>("3"));
}

} // namespace
} // namespace ovl
