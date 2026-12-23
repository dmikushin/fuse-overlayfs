// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the `#[cfg(test)] mod tests` of src/node.rs (20 tests, same names).

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "node.hpp"

using namespace ovl;

namespace {

// C++: Rust `b"x".to_vec()` -> std::string from bytes.
std::string bytes(const char *s) { return std::string(s); }

// C++: Rust `Option<T>` compared with `assert_eq!` reads as an optional pair.
using NodeIdOpt = std::optional<NodeId>;

} // namespace

TEST(Node, test_create_node) {
    OvlNode node(bytes("file"), 0, 100, 1, false);
    EXPECT_EQ(node.name, bytes("file"));
    EXPECT_FALSE(node.is_dir());
}

TEST(Node, test_create_dir_node) {
    NodeArena arena;
    OvlNode dir(bytes("dir"), 0, 200, 1, true);
    EXPECT_TRUE(dir.is_dir());

    OvlNode child(bytes("file"), 0, 300, 1, false);
    NodeId child_id = arena.insert(std::move(child));
    dir.insert_child(bytes("file"), child_id);

    EXPECT_TRUE(dir.get_child(bytes("file")).has_value());
    EXPECT_FALSE(dir.get_child(bytes("nonexistent")).has_value());
}

// C++: not a Rust test (node.rs has none for a re-insert). Rust's
// HashMap::insert returns the OLD value for the key; C++ insert_or_assign's
// iterator reads the NEW one, which made insert_child report the id it had
// just written (review N3, reproduced in
// ~/scratch/fuse-overlayfs-cpp/review/leaftest/node_insert_check.cpp).
TEST(Node, test_insert_child_returns_previous_id) {
    NodeArena arena;
    OvlNode dir_node(bytes("dir"), 0, 200, 1, true);

    OvlNode first_node(bytes("x"), 0, 300, 1, false);
    NodeId first = arena.insert(std::move(first_node));
    EXPECT_FALSE(dir_node.insert_child(bytes("x"), first).has_value());

    OvlNode second_node(bytes("y"), 0, 301, 1, false);
    NodeId second = arena.insert(std::move(second_node));
    std::optional<NodeId> previous = dir_node.insert_child(bytes("x"), second);
    ASSERT_TRUE(previous.has_value());
    EXPECT_EQ(*previous, first) << "insert_child must return the REPLACED id";
    EXPECT_EQ(dir_node.get_child(bytes("x")), std::optional<NodeId>(second));
}

TEST(Node, test_node_arena) {
    NodeArena arena;
    OvlNode node(bytes("a"), 0, 100, 1, false);
    NodeId id = arena.insert(std::move(node));
    EXPECT_TRUE(arena.contains_key(id));
    EXPECT_EQ(arena.get(id)->name, bytes("a"));

    std::unique_ptr<OvlNode> removed = arena.remove(id);
    EXPECT_TRUE(removed != nullptr);
    EXPECT_FALSE(arena.contains_key(id));
}

TEST(Node, test_inode_table_register) {
    InodeTable table;
    NodeArena arena;
    OvlNode node(bytes("a"), 0, 100, 1, false);
    NodeId node_id = arena.insert(std::move(node));
    auto registered = table.register_node(arena, node_id, 100, 1, 0100644, false);
    ASSERT_TRUE(registered.has_value());
    uint64_t fuse_ino = registered->first;
    EXPECT_EQ(fuse_ino, 100u);
}

TEST(Node, test_inode_table_forget) {
    InodeTable table;
    NodeArena arena;
    OvlNode node(bytes("a"), 0, 100, 1, false);
    NodeId node_id = arena.insert(std::move(node));
    auto registered = table.register_node(arena, node_id, 100, 1, 0100644, false);
    ASSERT_TRUE(registered.has_value());
    uint64_t fuse_ino = registered->first;

    table.inc_lookup(InodeKey{100, 1});
    EXPECT_TRUE(table.forget(fuse_ino, 1));
}

TEST(Node, test_inode_table_hardlink_upper) {
    InodeTable table;
    NodeArena arena;

    OvlNode node1(bytes("a"), 0, 100, 1, false);
    NodeId id1 = arena.insert(std::move(node1));
    auto reg1 = table.register_node(arena, id1, 100, 1, 0100644, false);
    ASSERT_TRUE(reg1.has_value());
    uint64_t fuse1 = reg1->first;

    OvlNode node2(bytes("b"), 0, 100, 1, false);
    NodeId id2 = arena.insert(std::move(node2));
    auto reg2 = table.register_node(arena, id2, 100, 1, 0100644, false);
    ASSERT_TRUE(reg2.has_value());
    uint64_t fuse2 = reg2->first;

    EXPECT_EQ(fuse1, fuse2);
}

TEST(Node, test_inode_table_hardlink_lower_broken) {
    InodeTable table;
    NodeArena arena;

    OvlNode parent(bytes("root"), 0, 1, 1, true);
    NodeId parent_id = arena.insert(std::move(parent));

    OvlNode node1(bytes("a"), 0, 100, 1, false);
    node1.parent = NodeIdOpt(parent_id);
    NodeId id1 = arena.insert(std::move(node1));
    auto reg1 = table.register_node(arena, id1, 100, 1, 0100644, true);
    ASSERT_TRUE(reg1.has_value());
    uint64_t fuse1 = reg1->first;

    OvlNode node2(bytes("b"), 0, 100, 1, false);
    node2.parent = NodeIdOpt(parent_id);
    NodeId id2 = arena.insert(std::move(node2));
    auto reg2 = table.register_node(arena, id2, 100, 1, 0100644, true);
    ASSERT_TRUE(reg2.has_value());
    uint64_t fuse2 = reg2->first;

    EXPECT_NE(fuse1, fuse2);
    EXPECT_TRUE(table.is_underlying_hardlink(fuse1));
    EXPECT_TRUE(table.is_underlying_hardlink(fuse2));
}

// A lower-layer file with nlink > 1 must be broken out into its own FUSE
// inode on the very first registration, so the raw inode number is never
// used (nor later reused) as a FUSE inode for a hardlink alias.
TEST(Node, test_inode_table_lower_hardlink_broken_eagerly) {
    InodeTable table;
    NodeArena arena;

    OvlNode node(bytes("a"), 0, 100, 1, false);
    node.tmp_nlink = 2;
    NodeId id = arena.insert(std::move(node));
    auto reg = table.register_node(arena, id, 100, 1, 0100644, true);
    ASSERT_TRUE(reg.has_value());
    uint64_t fuse = reg->first;

    // Not the raw inode number, and flagged as a broken hardlink.
    EXPECT_NE(fuse, 100u);
    EXPECT_TRUE(table.is_underlying_hardlink(fuse));

    // Re-registering the same node is idempotent (stable per-node inode).
    auto reg2 = table.register_node(arena, id, 100, 1, 0100644, true);
    ASSERT_TRUE(reg2.has_value());
    uint64_t fuse2 = reg2->first;
    EXPECT_EQ(fuse, fuse2);
}

// A lower-layer file with a single link keeps the raw inode number as its
// FUSE inode (passthrough / ino stability preserved).
TEST(Node, test_inode_table_lower_single_link_natural) {
    InodeTable table;
    NodeArena arena;

    OvlNode node(bytes("a"), 0, 100, 1, false);
    node.tmp_nlink = 1;
    NodeId id = arena.insert(std::move(node));
    auto reg = table.register_node(arena, id, 100, 1, 0100644, true);
    ASSERT_TRUE(reg.has_value());
    uint64_t fuse = reg->first;

    EXPECT_EQ(fuse, 100u);
    EXPECT_FALSE(table.is_underlying_hardlink(fuse));
}

namespace {

// Helper: resolve a fuse_ino to a node the way overlay::lookup_node_id does.
std::optional<NodeId> resolve(const InodeTable &table, const NodeArena &arena, uint64_t fuse_ino) {
    const OvlIno *ovl = table.fuse_to_ino(fuse_ino);
    if (ovl == nullptr) {
        return std::nullopt;
    }
    for (NodeId id : ovl->nodes) {
        if (arena.contains_key(id)) {
            return id;
        }
    }
    return std::nullopt;
}

// Build the test-11 tree: three lower hardlinks o/orig, usr/lib/link,
// usr/share/x/l3, all sharing (ino=500, dev=9). Returns their NodeIds.
std::array<NodeId, 3> build_tree(NodeArena &arena) {
    OvlNode root(bytes(""), 1, 1, 9, true);
    NodeId root_id = arena.insert(std::move(root));
    auto mk_dir = [&arena](const std::string &name, uint64_t ino, NodeId parent) {
        OvlNode d(name, 1, ino, 9, true);
        d.parent = NodeIdOpt(parent);
        NodeId id = arena.insert(std::move(d));
        arena.get_mut(parent)->insert_child(name, id);
        return id;
    };
    auto mk_file = [&arena](const std::string &name, NodeId parent) {
        OvlNode f(name, 1, 500, 9, false);
        f.parent = NodeIdOpt(parent);
        // Three hardlinks share inode 500 in the lower layer.
        f.tmp_nlink = 3;
        NodeId id = arena.insert(std::move(f));
        arena.get_mut(parent)->insert_child(name, id);
        return id;
    };
    NodeId o = mk_dir(bytes("o"), 10, root_id);
    NodeId usr = mk_dir(bytes("usr"), 11, root_id);
    NodeId lib = mk_dir(bytes("lib"), 12, usr);
    NodeId share = mk_dir(bytes("share"), 13, usr);
    NodeId x = mk_dir(bytes("x"), 14, share);
    NodeId orig = mk_file(bytes("orig"), o);
    NodeId link = mk_file(bytes("link"), lib);
    NodeId l3 = mk_file(bytes("l3"), x);
    return {orig, link, l3};
}

// Register a lower hardlink the way lookup/readdirplus does and inc its lookup.
uint64_t reg(InodeTable &table, const NodeArena &arena, NodeId id) {
    auto registered = table.register_node(arena, id, 500, 9, 0100664, true);
    EXPECT_TRUE(registered.has_value());
    if (!registered.has_value()) {
        return 0;
    }
    uint64_t fuse = registered->first;
    table.inc_lookup(registered->second);
    return fuse;
}

} // namespace

// Every alias must resolve back to its own node, no matter the order of
// registration and forget cycles.  This mirrors test-11 in test-hardlinks.sh.
TEST(Node, test_lower_hardlink_alias_resolution_all_orders) {
    const std::array<std::array<size_t, 3>, 6> orders = {{
        {0, 1, 2},
        {0, 2, 1},
        {1, 0, 2},
        {1, 2, 0},
        {2, 0, 1},
        {2, 1, 0},
    }};
    for (const std::array<size_t, 3> &order : orders) {
        InodeTable table;
        NodeArena arena;
        std::array<NodeId, 3> tree = build_tree(arena);
        std::array<NodeId, 3> nodes = tree;
        const std::array<std::string, 3> paths = {
            bytes("o/orig"),
            bytes("usr/lib/link"),
            bytes("usr/share/x/l3"),
        };

        // Register all three in this order (simulates readdirplus of dirs).
        std::array<uint64_t, 3> fuse = {0, 0, 0};
        for (size_t i : order) {
            fuse[i] = reg(table, arena, nodes[i]);
        }

        // Each alias's fuse_ino must resolve to the correct node/path.
        for (size_t i = 0; i < 3; ++i) {
            auto resolved = resolve(table, arena, fuse[i]);
            // C++: the Rust message renders `order` with {:?}; the C++ escape
            // prints the same six indices through an ostream.
            ASSERT_TRUE(resolved.has_value()) << "order resolves";
            EXPECT_EQ(compute_path(arena, *resolved), paths[i])
                << "alias " << i << " (fuse 0x" << std::hex << fuse[i] << std::dec
                << ") resolved to wrong node";
        }
    }
}

// Simulate the kernel forgetting the broken aliases (entry_timeout=0) and
// then re-looking-up "link" at chmod time.  It must still resolve to link.
TEST(Node, test_lower_hardlink_forget_then_relookup) {
    InodeTable table;
    NodeArena arena;
    std::array<NodeId, 3> tree = build_tree(arena);
    NodeId orig = tree[0];
    NodeId link = tree[1];
    NodeId l3 = tree[2];

    // readdirplus registers all three; every lower hardlink is broken out
    // into its own FUSE inode, so none of them shares the raw inode number.
    uint64_t f_orig = reg(table, arena, orig);
    uint64_t f_link = reg(table, arena, link);
    uint64_t f_l3 = reg(table, arena, l3);

    // Broken aliases have entry_timeout 0 -> kernel forgets them.
    EXPECT_TRUE(table.is_underlying_hardlink(f_link));
    EXPECT_TRUE(table.is_underlying_hardlink(f_l3));
    table.forget(f_link, 1);
    table.forget(f_l3, 1);

    // chmod re-looks-up "link".
    uint64_t f_link2 = reg(table, arena, link);
    auto resolved = resolve(table, arena, f_link2);
    ASSERT_TRUE(resolved.has_value()) << "resolves";
    EXPECT_EQ(compute_path(arena, *resolved), bytes("usr/lib/link"));
    // And orig must still resolve to orig.
    auto r_orig = resolve(table, arena, f_orig);
    ASSERT_TRUE(r_orig.has_value()) << "resolves";
    EXPECT_EQ(compute_path(arena, *r_orig), bytes("o/orig"));
}

TEST(Node, test_fuse_ino_matches_fs_ino) {
    InodeTable table;
    NodeArena arena;
    for (uint64_t ino : {100ull, 200ull, 40000000ull, 40000001ull}) {
        OvlNode node(std::string("f") + std::to_string(ino), 0, ino, 1, false);
        NodeId node_id = arena.insert(std::move(node));
        auto registered = table.register_node(arena, node_id, ino, 1, 0100644, false);
        ASSERT_TRUE(registered.has_value());
        uint64_t fuse_ino = registered->first;
        EXPECT_EQ(fuse_ino, ino);
    }
}

TEST(Node, test_multi_device_no_collision) {
    InodeTable table;
    NodeArena arena;
    table.set_same_device(false);

    OvlNode node1(bytes("a"), 0, 100, 1, false);
    NodeId id1 = arena.insert(std::move(node1));
    auto reg1 = table.register_node(arena, id1, 100, 1, 0100644, false);
    ASSERT_TRUE(reg1.has_value());
    uint64_t fuse1 = reg1->first;

    OvlNode node2(bytes("b"), 0, 100, 2, false);
    NodeId id2 = arena.insert(std::move(node2));
    auto reg2 = table.register_node(arena, id2, 100, 2, 0100644, false);
    ASSERT_TRUE(reg2.has_value());
    uint64_t fuse2 = reg2->first;

    EXPECT_NE(fuse1, fuse2);
}

TEST(Node, test_compute_path_root) {
    NodeArena arena;
    OvlNode root(bytes(""), 0, 1, 1, true);
    NodeId root_id = arena.insert(std::move(root));
    EXPECT_EQ(compute_path(arena, root_id), bytes("."));
}

TEST(Node, test_compute_path_direct_child) {
    NodeArena arena;
    OvlNode root(bytes(""), 0, 1, 1, true);
    NodeId root_id = arena.insert(std::move(root));

    OvlNode child(bytes("foo"), 0, 2, 1, false);
    child.parent = NodeIdOpt(root_id);
    NodeId child_id = arena.insert(std::move(child));
    arena.get_mut(root_id)->insert_child(bytes("foo"), child_id);

    EXPECT_EQ(compute_path(arena, child_id), bytes("foo"));
}

TEST(Node, test_compute_path_deep_tree) {
    NodeArena arena;
    OvlNode root(bytes(""), 0, 1, 1, true);
    NodeId root_id = arena.insert(std::move(root));

    OvlNode dir_a(bytes("a"), 0, 2, 1, true);
    dir_a.parent = NodeIdOpt(root_id);
    NodeId dir_a_id = arena.insert(std::move(dir_a));
    arena.get_mut(root_id)->insert_child(bytes("a"), dir_a_id);

    OvlNode dir_b(bytes("b"), 0, 3, 1, true);
    dir_b.parent = NodeIdOpt(dir_a_id);
    NodeId dir_b_id = arena.insert(std::move(dir_b));
    arena.get_mut(dir_a_id)->insert_child(bytes("b"), dir_b_id);

    OvlNode file_c(bytes("c"), 0, 4, 1, false);
    file_c.parent = NodeIdOpt(dir_b_id);
    NodeId file_c_id = arena.insert(std::move(file_c));
    arena.get_mut(dir_b_id)->insert_child(bytes("c"), file_c_id);

    // Verify compute_path matches stored path for all nodes
    EXPECT_EQ(compute_path(arena, root_id), bytes("."));
    EXPECT_EQ(compute_path(arena, dir_a_id), bytes("a"));
    EXPECT_EQ(compute_path(arena, dir_b_id), bytes("a/b"));
    EXPECT_EQ(compute_path(arena, file_c_id), bytes("a/b/c"));
}

TEST(Node, test_compute_path_after_rename) {
    // Simulate renaming a/b/c -> a/d/c by changing parent
    NodeArena arena;
    OvlNode root(bytes(""), 0, 1, 1, true);
    NodeId root_id = arena.insert(std::move(root));

    OvlNode dir_a(bytes("a"), 0, 2, 1, true);
    dir_a.parent = NodeIdOpt(root_id);
    NodeId dir_a_id = arena.insert(std::move(dir_a));

    OvlNode dir_b(bytes("b"), 0, 3, 1, true);
    dir_b.parent = NodeIdOpt(dir_a_id);
    NodeId dir_b_id = arena.insert(std::move(dir_b));

    OvlNode file_c(bytes("c"), 0, 4, 1, false);
    file_c.parent = NodeIdOpt(dir_b_id);
    NodeId file_c_id = arena.insert(std::move(file_c));
    arena.get_mut(dir_b_id)->insert_child(bytes("c"), file_c_id);

    // "Rename" dir_b from "b" to "d" (just change name + parent stays)
    arena.get_mut(dir_b_id)->name = bytes("d");

    // compute_path reflects the rename immediately, no descendant walk needed
    EXPECT_EQ(compute_path(arena, dir_b_id), bytes("a/d"));
    EXPECT_EQ(compute_path(arena, file_c_id), bytes("a/d/c"));
}

TEST(Node, test_compute_path_reparent) {
    // Move dir_b from under dir_a to under root
    NodeArena arena;
    OvlNode root(bytes(""), 0, 1, 1, true);
    NodeId root_id = arena.insert(std::move(root));

    OvlNode dir_a(bytes("a"), 0, 2, 1, true);
    dir_a.parent = NodeIdOpt(root_id);
    NodeId dir_a_id = arena.insert(std::move(dir_a));

    OvlNode dir_b(bytes("b"), 0, 3, 1, true);
    dir_b.parent = NodeIdOpt(dir_a_id);
    NodeId dir_b_id = arena.insert(std::move(dir_b));

    OvlNode file(bytes("f"), 0, 4, 1, false);
    file.parent = NodeIdOpt(dir_b_id);
    NodeId file_id = arena.insert(std::move(file));

    EXPECT_EQ(compute_path(arena, file_id), bytes("a/b/f"));

    // Reparent dir_b to root
    arena.get_mut(dir_b_id)->parent = NodeIdOpt(root_id);
    EXPECT_EQ(compute_path(arena, dir_b_id), bytes("b"));
    EXPECT_EQ(compute_path(arena, file_id), bytes("b/f"));
}

TEST(Node, test_rename_lazy_paths) {
    // With lazy path computation, rename only updates name + parent.
    // All descendant paths are automatically correct via compute_path().
    NodeArena arena;
    OvlNode root(bytes(""), 0, 1, 1, true);
    NodeId root_id = arena.insert(std::move(root));

    OvlNode src_parent(bytes("src_parent"), 0, 2, 1, true);
    src_parent.parent = NodeIdOpt(root_id);
    NodeId src_parent_id = arena.insert(std::move(src_parent));

    OvlNode dst_parent(bytes("dst_parent"), 0, 3, 1, true);
    dst_parent.parent = NodeIdOpt(root_id);
    NodeId dst_parent_id = arena.insert(std::move(dst_parent));

    OvlNode old_dir(bytes("old_dir"), 0, 10, 1, true);
    old_dir.parent = NodeIdOpt(src_parent_id);
    NodeId dir_id = arena.insert(std::move(old_dir));
    arena.get_mut(src_parent_id)->insert_child(bytes("old_dir"), dir_id);

    OvlNode sub_dir(bytes("sub_dir"), 0, 20, 1, true);
    sub_dir.parent = NodeIdOpt(dir_id);
    NodeId sub_dir_id = arena.insert(std::move(sub_dir));
    arena.get_mut(dir_id)->insert_child(bytes("sub_dir"), sub_dir_id);

    OvlNode deep_file(bytes("deep_file"), 0, 30, 1, false);
    deep_file.parent = NodeIdOpt(sub_dir_id);
    NodeId deep_file_id = arena.insert(std::move(deep_file));
    arena.get_mut(sub_dir_id)->insert_child(bytes("deep_file"), deep_file_id);

    OvlNode file_txt(bytes("file.txt"), 0, 40, 1, false);
    file_txt.parent = NodeIdOpt(dir_id);
    NodeId file_txt_id = arena.insert(std::move(file_txt));
    arena.get_mut(dir_id)->insert_child(bytes("file.txt"), file_txt_id);

    // Before rename
    EXPECT_EQ(compute_path(arena, dir_id), bytes("src_parent/old_dir"));
    EXPECT_EQ(compute_path(arena, sub_dir_id), bytes("src_parent/old_dir/sub_dir"));
    EXPECT_EQ(compute_path(arena, deep_file_id), bytes("src_parent/old_dir/sub_dir/deep_file"));
    EXPECT_EQ(compute_path(arena, file_txt_id), bytes("src_parent/old_dir/file.txt"));

    // Rename: just update name + parent. O(1), no descendant walk
    if (OvlNode *node = arena.get_mut(dir_id)) {
        node->name = bytes("new_dir");
        node->name_hash = fnv1a_name_hash_pub(bytes("new_dir"));
        node->parent = NodeIdOpt(dst_parent_id);
    }

    // All paths automatically correct
    EXPECT_EQ(compute_path(arena, dir_id), bytes("dst_parent/new_dir"));
    EXPECT_EQ(compute_path(arena, sub_dir_id), bytes("dst_parent/new_dir/sub_dir"));
    EXPECT_EQ(compute_path(arena, deep_file_id), bytes("dst_parent/new_dir/sub_dir/deep_file"));
    EXPECT_EQ(compute_path(arena, file_txt_id), bytes("dst_parent/new_dir/file.txt"));

    // Children maps preserved
    EXPECT_TRUE(arena.get(dir_id)->get_child(bytes("sub_dir")).has_value());
    EXPECT_TRUE(arena.get(dir_id)->get_child(bytes("file.txt")).has_value());
    EXPECT_TRUE(arena.get(sub_dir_id)->get_child(bytes("deep_file")).has_value());
}

TEST(Node, test_hardlink_removal_still_finds_live_node) {
    // Simulate two hardlinks (perl, perl5.36.0) sharing the same inode.
    // After removing one hardlink, fuse_to_ino should still return the
    // remaining node via the OvlIno.nodes set.
    InodeTable table;
    NodeArena arena;

    // Create parent directory
    OvlNode parent(bytes("bin"), 0, 50, 1, true);
    parent.parent = std::nullopt;
    NodeId parent_id = arena.insert(std::move(parent));

    // Create two hardlinks: perl and perl5.36.0 (same ino=100, dev=1)
    OvlNode perl(bytes("perl"), 0, 100, 1, false);
    perl.parent = NodeIdOpt(parent_id);
    NodeId perl_id = arena.insert(std::move(perl));
    arena.get_mut(parent_id)->insert_child(bytes("perl"), perl_id);

    OvlNode perl536(bytes("perl5.36.0"), 0, 100, 1, false);
    perl536.parent = NodeIdOpt(parent_id);
    NodeId perl536_id = arena.insert(std::move(perl536));
    arena.get_mut(parent_id)->insert_child(bytes("perl5.36.0"), perl536_id);

    // Register both on upper layer -- they share the same (ino, dev) = (100, 1)
    auto reg1 = table.register_node(arena, perl_id, 100, 1, 0100755, false);
    ASSERT_TRUE(reg1.has_value());
    uint64_t fuse1 = reg1->first;
    auto reg2 = table.register_node(arena, perl536_id, 100, 1, 0100755, false);
    ASSERT_TRUE(reg2.has_value());
    uint64_t fuse2 = reg2->first;
    EXPECT_EQ(fuse1, fuse2) << "hardlinks must share the same FUSE inode";

    // Verify both nodes are in OvlIno.nodes
    InodeKey key{100, 1};
    const OvlIno *ovl_ino = table.get_by_key(key);
    ASSERT_TRUE(ovl_ino != nullptr);
    EXPECT_TRUE(ovl_ino->nodes.contains(perl_id));
    EXPECT_TRUE(ovl_ino->nodes.contains(perl536_id));

    // Simulate unlink of "perl": remove from OvlIno.nodes and arena
    table.remove_node_id(key, perl_id);
    arena.remove(perl_id);

    // The remaining node (perl5.36.0) should still be findable
    ovl_ino = table.get_by_key(key);
    ASSERT_TRUE(ovl_ino != nullptr);
    EXPECT_FALSE(ovl_ino->nodes.contains(perl_id)) << "removed node should not be in nodes set";
    EXPECT_TRUE(ovl_ino->nodes.contains(perl536_id))
        << "remaining node should still be in nodes set";

    // Iterate through nodes and find the first live one (what lookup_node_id does)
    // C++: Rust `iter().copied().find(..)` reads as find_if.
    auto it = std::find_if(ovl_ino->nodes.begin(), ovl_ino->nodes.end(),
                           [&arena](NodeId id) { return arena.contains_key(id); });
    NodeIdOpt live_node;
    if (it != ovl_ino->nodes.end()) {
        live_node = *it;
    }
    // C++: `assert_eq!(live_node, Some(perl536_id))` -- an Option<NodeId> pair.
    EXPECT_EQ(live_node, NodeIdOpt(perl536_id)) << "should find the remaining live node";
}

// C++ deviation from the Rust oracle: a node whose underlying inode is
// unknown (ino == 0) has no natural key.  The oracle keyed it under {0, dev},
// so two such nodes shared one Fuse inode as "hardlinks" (and the lookup
// fallback in ops_attr.cpp refused to register a non-directory at all and
// replied nodeid FUSE_ROOT_ID).  register_node gives each unknown-inode node
// its own synthetic Fuse inode now (src/node.cpp register_synthetic), stable
// across repeated registrations via node_map, and never 0 or FUSE_ROOT_ID.
TEST(Node, test_inode_table_unknown_ino_unique_per_node) {
    InodeTable table;
    NodeArena arena;

    OvlNode file1(bytes("a"), 0, 0, 1, false);
    NodeId id1 = arena.insert(std::move(file1));
    OvlNode file2(bytes("b"), 0, 0, 1, false);
    NodeId id2 = arena.insert(std::move(file2));
    OvlNode dir1(bytes("d1"), 0, 0, 1, true);
    NodeId did1 = arena.insert(std::move(dir1));
    OvlNode dir2(bytes("d2"), 0, 0, 1, true);
    NodeId did2 = arena.insert(std::move(dir2));

    auto r1 = table.register_node(arena, id1, 0, 1, 0100644, false);
    ASSERT_TRUE(r1.has_value());
    auto r2 = table.register_node(arena, id2, 0, 1, 0100644, false);
    ASSERT_TRUE(r2.has_value());
    auto rd1 = table.register_node(arena, did1, 0, 1, 0040755, false);
    ASSERT_TRUE(rd1.has_value());
    auto rd2 = table.register_node(arena, did2, 0, 1, 0040755, false);
    ASSERT_TRUE(rd2.has_value());

    for (uint64_t ino : {r1->first, r2->first, rd1->first, rd2->first}) {
        EXPECT_GE(ino, 2u) << "entry nodeid must not be 0 or FUSE_ROOT_ID";
    }
    EXPECT_NE(r1->first, r2->first) << "unknown-inode files must not share an inode";
    EXPECT_NE(rd1->first, rd2->first) << "unknown-inode directories must not share an inode";
    EXPECT_NE(r1->first, rd1->first);
    EXPECT_FALSE(table.is_underlying_hardlink(r1->first))
        << "an unknown inode keeps the normal entry timeout";

    // Same node, same number on every registration and through the fast path.
    auto r1_again = table.register_node(arena, id1, 0, 1, 0100644, false);
    ASSERT_TRUE(r1_again.has_value());
    EXPECT_EQ(r1_again->first, r1->first);
    auto found = table.lookup_registered(id1, 0, 1);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->first, r1->first);

    // forget() drops the synthetic mapping; a later lookup gets a fresh number.
    table.inc_lookup(r1->second);
    EXPECT_TRUE(table.forget(r1->first, 1));
    auto r1_new = table.register_node(arena, id1, 0, 1, 0100644, false);
    ASSERT_TRUE(r1_new.has_value());
    EXPECT_GE(r1_new->first, 2u);
    EXPECT_NE(r1_new->first, r1->first);
}
