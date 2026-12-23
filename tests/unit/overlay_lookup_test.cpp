// SPDX-License-Identifier: GPL-2.0-or-later
//
// Behavioural tests of OverlayFs::lookup's entry reply (src/overlay/ops_attr.cpp).
// They build a real lower layer on disk, drive OverlayFs::lookup directly with
// a ReplySender::AssertSender that captures the reply bytes, and decode the
// fuse_out_header / fuse_entry_out the kernel would see.
//
// What is pinned here: an entry reply must never carry a reserved nodeid.
// fs/fuse/dir.c fuse_lookup_name() treats nodeid 0 as "same as -ENOENT, but
// with valid timeout" -- with the daemon's 1e9 s entry timeout that is a
// permanent ENOENT for a name that exists -- and invalid_nodeid() rejects both
// 0 and FUSE_ROOT_ID (readdirplus answers EIO; lookup with FUSE_ROOT_ID marks
// the root inode FUSE_I_BAD in fuse_iget and returns EIO).  The Rust oracle
// replied FUSE_ROOT_ID for a non-directory whose tmp_ino was 0; the port
// registers such a node under a synthetic inode instead.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "config.hpp"
#include "direct.hpp"
#include "fuse/reply.hpp"
#include "fuse/request.hpp"
#include "layer.hpp"
#include "node.hpp"
#include "overlay.hpp"
#include "sys/stdfs.hpp"

namespace ovl {
namespace {

// A throwaway lower + workdir tree in the system temp directory.
class Tree {
public:
    Tree() {
        char tmpl[] = "/tmp/ovl-lookuptest-XXXXXX";
        char *made = ::mkdtemp(tmpl);
        EXPECT_NE(made, nullptr) << "mkdtemp failed";
        base_ = made != nullptr ? made : "";
        if (base_.empty())
            return;
        lower_ = base_ + "/lower";
        workdir_ = base_ + "/workdir";
        mkdir_p(lower_);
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

    static void mkdir_p(const std::string &path) {
        if (::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
            ADD_FAILURE() << "mkdir " << path << ": " << std::strerror(errno);
        }
    }

    const std::string &lower() const { return lower_; }
    const std::string &workdir() const { return workdir_; }

private:
    std::string base_;
    std::string lower_;
    std::string workdir_;
};

// A decoded reply: either an error or an entry.
struct Captured {
    bool called = false;
    int32_t error = 0; // fuse_out_header.error: negative errno, or 0 for an entry
    uint32_t len = 0;
    fuse::ll::fuse_entry_out entry{};
};

// OverlayFs over a single lower layer, with the workdir open.
struct Fs {
    OverlayConfig config{};
    std::unique_ptr<OverlayFs> fs;
    int workdir_fd = -1;

    bool init(const Tree &tree) {
        auto ds = std::make_unique<DirectAccess>();
        if (!ds->load_data_source(tree.lower())) {
            return false;
        }
        std::vector<OvlLayer> layers;
        layers.push_back(OvlLayer::from_datasource(std::move(ds), /*low=*/true));
        workdir_fd = ::open(tree.workdir().c_str(), O_RDONLY | O_DIRECTORY);
        if (workdir_fd < 0) {
            return false;
        }
        fs = std::make_unique<OverlayFs>(std::move(config), std::move(layers), workdir_fd,
                                         std::shared_ptr<NotifierSlot>(),
                                         BusyLock(std::optional<sys::UniqueFd>()));
        return true;
    }

    ~Fs() {
        if (workdir_fd >= 0)
            ::close(workdir_fd);
    }
};

// Insert a child node into the mount root bypassing the directory scan, as a
// scan with an unknown inode does (load_dir_impl: d_ino 0, or the statat
// failure fallback to d_ino).  Returns the node's arena id.
NodeId add_root_child(Fs &h, const std::string &name, uint64_t ino, uint64_t dev, bool is_dir,
                      uint32_t mode) {
    auto inner = h.fs->inner.write();
    const NodeId root_id = inner->root_id;
    OvlNode child(name, 0, ino, dev, is_dir);
    child.mode = mode;
    child.parent = root_id;
    const NodeId child_id = inner->nodes.insert(std::move(child));
    OvlNode *root = inner->nodes.get_mut(root_id);
    EXPECT_NE(root, nullptr);
    if (root != nullptr) {
        root->insert_child(name, child_id);
    }
    return child_id;
}

Captured do_lookup(OverlayFs &fs, INodeNo parent, std::string_view name) {
    auto box = std::make_shared<fuse::ReplySender::AssertCollector>();
    fuse::ReplyEntry reply =
        fuse::ReplyEntry::new_(0x1234, fuse::ReplySender(fuse::ReplySender::AssertSender{box}));
    static const fuse::Request req{};
    fs.lookup(req, parent, name, std::move(reply));

    Captured out;
    out.called = box->called;
    if (box->received.size() < sizeof(fuse::ll::fuse_out_header)) {
        return out;
    }
    fuse::ll::fuse_out_header hdr{};
    std::memcpy(&hdr, box->received.data(), sizeof(hdr));
    out.len = hdr.len;
    out.error = hdr.error;
    if (hdr.error == 0 && box->received.size() >=
                              sizeof(fuse::ll::fuse_out_header) + sizeof(fuse::ll::fuse_entry_out)) {
        std::memcpy(&out.entry, box->received.data() + sizeof(fuse::ll::fuse_out_header),
                    sizeof(out.entry));
    }
    return out;
}

// A name whose node exists but whose underlying inode is unknown still gets a
// real registered nodeid: never 0 (negative dentry forever), never
// FUSE_ROOT_ID (EIO; marks the root inode FUSE_I_BAD).
TEST(OverlayLookup, unknown_ino_file_replies_registered_nodeid) {
    Tree tree;
    tree.mkfile(tree.lower() + "/lf");
    Fs h;
    ASSERT_TRUE(h.init(tree));

    const NodeId child_id = add_root_child(h, "lf", /*ino=*/0, /*dev=*/0, /*is_dir=*/false,
                                            S_IFREG | 0644);

    const Captured r = do_lookup(*h.fs, INodeNo::ROOT, "lf");
    ASSERT_TRUE(r.called);
    ASSERT_EQ(r.error, 0) << "lookup must answer an entry, not an error";
    EXPECT_EQ(r.len, sizeof(fuse::ll::fuse_out_header) + sizeof(fuse::ll::fuse_entry_out));
    EXPECT_NE(r.entry.nodeid, 0u);
    EXPECT_NE(r.entry.nodeid, INodeNo::ROOT.v);
    EXPECT_GE(r.entry.nodeid, 2u);
    EXPECT_EQ(r.entry.attr.ino, r.entry.nodeid);
    EXPECT_EQ(r.entry.attr.mode & S_IFMT, static_cast<uint32_t>(S_IFREG));

    // The nodeid resolves back to the node through the inode table.
    {
        auto inner = h.fs->inner.read();
        EXPECT_EQ(inner->lookup_node_id(r.entry.nodeid), std::optional<NodeId>(child_id));
    }

    // A second lookup (the fast path, via node_map) returns the same nodeid.
    const Captured again = do_lookup(*h.fs, INodeNo::ROOT, "lf");
    ASSERT_TRUE(again.called);
    ASSERT_EQ(again.error, 0);
    EXPECT_EQ(again.entry.nodeid, r.entry.nodeid);
}

// Two unknown-inode directories must not collapse onto one nodeid (they used
// to share key {0, dev} as directories are registered even with tmp_ino 0).
TEST(OverlayLookup, unknown_ino_directories_get_distinct_nodeids) {
    Tree tree;
    Tree::mkdir_p(tree.lower() + "/d1");
    Tree::mkdir_p(tree.lower() + "/d2");
    Fs h;
    ASSERT_TRUE(h.init(tree));

    add_root_child(h, "d1", 0, 0, /*is_dir=*/true, S_IFDIR | 0755);
    add_root_child(h, "d2", 0, 0, /*is_dir=*/true, S_IFDIR | 0755);

    const Captured a = do_lookup(*h.fs, INodeNo::ROOT, "d1");
    const Captured b = do_lookup(*h.fs, INodeNo::ROOT, "d2");
    ASSERT_TRUE(a.called);
    ASSERT_TRUE(b.called);
    ASSERT_EQ(a.error, 0);
    ASSERT_EQ(b.error, 0);
    EXPECT_GE(a.entry.nodeid, 2u);
    EXPECT_GE(b.entry.nodeid, 2u);
    EXPECT_NE(a.entry.nodeid, b.entry.nodeid);
}

// Baseline: an ordinary scanned file (real underlying inode) keeps the fs
// inode number as its nodeid.
TEST(OverlayLookup, real_file_replies_fs_inode) {
    Tree tree;
    tree.mkfile(tree.lower() + "/lf");
    struct stat st {};
    ASSERT_EQ(::lstat((tree.lower() + "/lf").c_str(), &st), 0);
    Fs h;
    ASSERT_TRUE(h.init(tree));

    const Captured r = do_lookup(*h.fs, INodeNo::ROOT, "lf");
    ASSERT_TRUE(r.called);
    ASSERT_EQ(r.error, 0);
    EXPECT_EQ(r.entry.nodeid, static_cast<uint64_t>(st.st_ino));
    EXPECT_EQ(r.entry.attr.ino, r.entry.nodeid);
}

// A missing name is an ENOENT reply (header error -ENOENT), not an entry.
TEST(OverlayLookup, missing_name_replies_enoent) {
    Tree tree;
    tree.mkfile(tree.lower() + "/lf");
    Fs h;
    ASSERT_TRUE(h.init(tree));

    const Captured r = do_lookup(*h.fs, INodeNo::ROOT, "nope");
    ASSERT_TRUE(r.called);
    EXPECT_EQ(r.error, -ENOENT);
}

} // namespace
} // namespace ovl
