// SPDX-License-Identifier: GPL-2.0-or-later
//
// Tests for FlatMap (src/fxhash_map.hpp), the open-addressing table that
// replaces std::unordered_map in NodeArena and InodeTable.

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "fxhash_map.hpp"
#include "node.hpp"

namespace {

using ovl::FlatMap;

struct FxU64 {
    size_t operator()(uint64_t v) const noexcept { return ovl::fxhash::one(v); }
};

// Constant hash: every key has home bucket 0, so the table is one long linear
// probe cluster and every erase runs the backward-shift loop over entries
// whose home bucket forces them across the hole.
struct ZeroHash {
    size_t operator()(uint64_t) const noexcept { return 0; }
};

} // namespace

// Differential test against std::unordered_map over a small key space so that
// inserts, overwrites, erases (including erasing an absent key), rehashes and
// clear() all happen repeatedly; after every operation the two maps agree on
// find/contains/size, and the FlatMap's iteration visits exactly the live keys.
TEST(FlatMap, matches_unordered_map_over_interleaved_ops) {
    FlatMap<uint64_t, uint64_t, FxU64> flat;
    std::unordered_map<uint64_t, uint64_t> ref;
    uint64_t rng = 0x9e3779b97f4a7c15ULL;
    auto next = [&rng]() {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };
    for (int step = 0; step < 200000; ++step) {
        const uint64_t key = next() % 400;
        const uint64_t value = next();
        switch (next() % 5) {
        case 0:
        case 1:
            flat.insert_or_assign(key, value);
            ref.insert_or_assign(key, value);
            break;
        case 2:
        case 3: {
            const size_t got = flat.erase(key);
            const size_t want = ref.erase(key);
            EXPECT_EQ(got, want);
            break;
        }
        default: {
            auto it = flat.find(key);
            auto rit = ref.find(key);
            ASSERT_EQ(it == flat.end(), rit == ref.end());
            if (it != flat.end()) {
                EXPECT_EQ(it->first, key);
                EXPECT_EQ(it->second, rit->second);
            }
            break;
        }
        }
        ASSERT_EQ(flat.size(), ref.size());
        if (step % 101 == 0) {
            for (uint64_t k = 0; k < 400; ++k) {
                auto it = flat.find(k);
                auto rit = ref.find(k);
                ASSERT_EQ(it == flat.end(), rit == ref.end()) << "key " << k;
                if (it != flat.end()) {
                    EXPECT_EQ(it->second, rit->second);
                }
            }
            size_t seen = 0;
            for (const auto &kv : flat) {
                auto rit = ref.find(kv.first);
                ASSERT_TRUE(rit != ref.end());
                EXPECT_EQ(kv.second, rit->second);
                ++seen;
            }
            EXPECT_EQ(seen, ref.size());
        }
    }
    // Drain through erase(key) and through erase(iterator) alternately.
    std::vector<uint64_t> keys;
    for (const auto &kv : flat) {
        keys.push_back(kv.first);
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i % 2 == 0) {
            EXPECT_EQ(flat.erase(keys[i]), 1u);
        } else {
            auto it = flat.find(keys[i]);
            ASSERT_TRUE(it != flat.end());
            flat.erase(it);
        }
    }
    EXPECT_TRUE(flat.empty());
    EXPECT_EQ(flat.begin(), flat.end());
    EXPECT_EQ(flat.find(keys.empty() ? 0 : keys[0]), flat.end());
}

// One home bucket for all keys: clusters grow to the full table and backward
// shift has to skip entries that sit at their own home bucket.
TEST(FlatMap, single_cluster_erase_every_order) {
    for (uint64_t stride = 1; stride <= 7; ++stride) {
        FlatMap<uint64_t, uint64_t, ZeroHash> flat;
        std::unordered_map<uint64_t, uint64_t> ref;
        constexpr uint64_t n = 90;
        for (uint64_t i = 0; i < n; ++i) {
            const uint64_t key = i * stride;
            flat.insert_or_assign(key, i);
            ref.insert_or_assign(key, i);
        }
        EXPECT_EQ(flat.size(), n);
        // Erase from both ends and the middle, checking every survivor after
        // each erase.
        std::vector<uint64_t> order;
        for (uint64_t i = 0; i < n; i += 3) {
            order.push_back(i * stride);
        }
        for (uint64_t i = 1; i < n; i += 3) {
            order.push_back(i * stride);
        }
        for (uint64_t i = 2; i < n; i += 3) {
            order.push_back(i * stride);
        }
        for (uint64_t key : order) {
            ASSERT_EQ(flat.erase(key), 1u);
            ref.erase(key);
            ASSERT_EQ(flat.size(), ref.size());
            for (uint64_t j = 0; j < n; ++j) {
                const uint64_t k = j * stride;
                auto it = flat.find(k);
                auto rit = ref.find(k);
                ASSERT_EQ(it == flat.end(), rit == ref.end()) << "key " << k;
                if (it != flat.end()) {
                    ASSERT_EQ(it->second, rit->second);
                }
            }
        }
        EXPECT_TRUE(flat.empty());
    }
}

// The payload lives behind unique_ptr: its address must not change while the
// table rehashes or erases other entries (the property NodeArena::get and
// InodeTable::fuse_to_ino callers rely on: they hand out and hold pointers to
// the pointee while later inserts happen).
TEST(FlatMap, unique_ptr_payload_address_stable_across_rehash_and_erase) {
    FlatMap<uint64_t, std::unique_ptr<int>, FxU64> flat;
    std::vector<int *> addresses;
    for (uint64_t i = 0; i < 1000; ++i) {
        flat.insert_or_assign(i, std::make_unique<int>(static_cast<int>(i)));
        addresses.push_back(flat.find(i)->second.get());
    }
    // Rehash much larger.
    for (uint64_t i = 1000; i < 50000; ++i) {
        flat.insert_or_assign(i, std::make_unique<int>(static_cast<int>(i)));
    }
    for (uint64_t i = 0; i < 1000; ++i) {
        EXPECT_EQ(flat.find(i)->second.get(), addresses[i]);
        EXPECT_EQ(*flat.find(i)->second, static_cast<int>(i));
    }
    // Erase half of the first thousand; the survivors keep their addresses
    // although backward shift moves their slots.
    for (uint64_t i = 0; i < 1000; i += 2) {
        EXPECT_EQ(flat.erase(i), 1u);
    }
    for (uint64_t i = 1; i < 1000; i += 2) {
        ASSERT_TRUE(flat.contains(i));
        EXPECT_EQ(flat.find(i)->second.get(), addresses[i]);
        EXPECT_EQ(*flat.find(i)->second, static_cast<int>(i));
    }
    // Overwriting an existing key destroys the old payload and stores the new.
    flat.insert_or_assign(1, std::make_unique<int>(42));
    ASSERT_TRUE(flat.contains(1));
    EXPECT_EQ(*flat.find(1)->second, 42);
    EXPECT_EQ(flat.size(), 50000u - 500u);
}

// insert_or_assign on an existing key replaces in place and does not change
// size; keys that hash to the same FxHash bucket from the test's point of view
// are not special-cased: the full key is compared.
TEST(FlatMap, insert_or_assign_replace_and_tag_collisions) {
    FlatMap<uint64_t, uint64_t, FxU64> flat;
    for (uint64_t i = 0; i < 64; ++i) {
        flat.insert_or_assign(i, i * 2);
    }
    for (uint64_t i = 0; i < 64; ++i) {
        flat.insert_or_assign(i, i * 3);
    }
    EXPECT_EQ(flat.size(), 64u);
    for (uint64_t i = 0; i < 64; ++i) {
        ASSERT_TRUE(flat.contains(i));
        EXPECT_EQ(flat.find(i)->second, i * 3);
    }
    EXPECT_FALSE(flat.contains(64));
}

// clear() destroys the elements, keeps the table usable, and the destructor
// destroys whatever is left.
TEST(FlatMap, clear_and_destructor_destroy_elements) {
    FlatMap<uint64_t, std::unique_ptr<uint64_t>, FxU64> flat;
    for (uint64_t i = 0; i < 100; ++i) {
        flat.insert_or_assign(i, std::make_unique<uint64_t>(i));
    }
    flat.clear();
    EXPECT_TRUE(flat.empty());
    EXPECT_EQ(flat.begin(), flat.end());
    for (uint64_t i = 0; i < 100; ++i) {
        EXPECT_EQ(flat.find(i), flat.end());
    }
    for (uint64_t i = 200; i < 300; ++i) {
        flat.insert_or_assign(i, std::make_unique<uint64_t>(i));
    }
    EXPECT_EQ(flat.size(), 100u);
}

// Move construction and assignment transfer the table.
TEST(FlatMap, move_transfers_entries) {
    FlatMap<uint64_t, uint64_t, FxU64> src;
    src.insert_or_assign(7, 70);
    src.insert_or_assign(8, 80);
    FlatMap<uint64_t, uint64_t, FxU64> dst(std::move(src));
    EXPECT_TRUE(src.empty());
    EXPECT_EQ(dst.size(), 2u);
    EXPECT_EQ(dst.find(7)->second, 70u);
    FlatMap<uint64_t, uint64_t, FxU64> other;
    other.insert_or_assign(9, 90);
    other = std::move(dst);
    EXPECT_EQ(other.size(), 2u);
    EXPECT_FALSE(other.contains(9));
    EXPECT_EQ(other.find(8)->second, 80u);
}

// The real FxHash functors used by node.hpp compile and hash distinct keys
// distinctly enough to fill a table without collisions on the low bits of
// sequential NodeIds.
TEST(FlatMap, fxhash_node_id_and_inode_key) {
    ovl::FxHash<ovl::NodeId> h_id;
    ovl::FxHash<ovl::InodeKey> h_key;
    ovl::FxHash<uint64_t> h_u64;
    EXPECT_EQ(h_id(ovl::NodeId(1)), h_u64(1));
    EXPECT_NE(h_key(ovl::InodeKey{1, 1}), h_key(ovl::InodeKey{1, 2}));
    FlatMap<ovl::NodeId, uint64_t, ovl::FxHash<ovl::NodeId>> map;
    for (uint64_t i = 1; i <= 1000; ++i) {
        map.insert_or_assign(ovl::NodeId(i), i);
    }
    for (uint64_t i = 1; i <= 1000; ++i) {
        ASSERT_TRUE(map.contains(ovl::NodeId(i)));
        EXPECT_EQ(map.find(ovl::NodeId(i))->second, i);
    }
}
