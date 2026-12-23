// SPDX-License-Identifier: GPL-2.0-or-later
//
// FlatMap: the open-addressing hash table used by the node arena and the
// inode table (node.cpp).
//
// C++: the Rust oracle stores its NodeArena::map, InodeTable::{table,
// fuse_map, node_map} in `rustc_hash::FxHashMap` (node.rs:57, 311-315), which
// is hashbrown's SwissTable with the FxHasher. The port had std::unordered_map
// (a node-based table, one heap allocation per entry, bucket chains): measured
// on the stat workload (cycles:u profiles) it cost NodeArena::get 30-32% of the
// daemon's user cycles, and 9.9% of the whole-process profile in
// reports/locks.md section 8 (reports/hashtbl.md).
//
// Layout, following hashbrown:
// - one flat array of slots (key/value pairs, constructed only while live);
// - a parallel array of control bytes, one per slot: 0xFF = empty, otherwise
//   the top 7 bits of the key's hash ("tag"), high bit clear;
// - the last 16 control bytes mirror the first 16 so a 16-wide group load
//   never needs a boundary branch;
// - probes advance by 16 slots at a time and compare the tag of all 16 slots
//   at once (SSE2; scalar fallback elsewhere), then compare the keys of the
//   matching lanes;
// - linear probing placement (first empty slot from the home bucket);
// - deletion is backward-shift: the following entries slide into the hole
//   while their home bucket forces them across it, so there are no
//   tombstones and a lookup never walks a dead slot;
// - growth doubles at 7/8 load. The minimum capacity is 16 (one group).
//
// Pointer stability: the map stores keys and values by value and moves them
// on rehash; the hot maps hold std::unique_ptr payloads, so the pointed-to
// OvlNode/OvlIno stays at the same address for its whole life (the same
// property the unordered_map+unique_ptr pair had). References to a slot
// itself (iterator, mapped value) are invalidated by insert/erase, exactly as
// unordered_map's are by rehash/erase; no caller holds one across those.

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace ovl {

namespace fxhash {
// rustc_hash's 64-bit FxHasher: add_to_hash(i) is
// `hash = (hash.rotate_left(5) ^ i).wrapping_mul(K)` starting from 0, and the
// derived Hash for a struct feeds its u64 fields in order (no length prefix).
// All keys of the maps in node.cpp are one or two u64 words, so only that
// path is implemented here.
inline constexpr uint64_t K = 0x517cc1b727220a95ULL;

inline constexpr uint64_t add(uint64_t h, uint64_t word) { return (std::rotl(h, 5) ^ word) * K; }

inline constexpr size_t one(uint64_t word) { return static_cast<size_t>(add(0, word)); }

inline constexpr size_t two(uint64_t a, uint64_t b) {
    return static_cast<size_t>(add(add(0, a), b));
}
} // namespace fxhash

template <typename K, typename V, typename Hash, typename Eq = std::equal_to<K>> class FlatMap {
public:
    using key_type = K;
    using mapped_type = V;
    using value_type = std::pair<K, V>;
    using size_type = std::size_t;

    FlatMap() noexcept = default;

    ~FlatMap() { destroy_all(); }

    // Keys and values of the maps here are copyable, but copying the table is
    // not a use the port has (NodeArena and InodeTable hold unique_ptrs and
    // were already non-copyable); a copy would also need its own slot
    // lifetime handling for no caller.
    FlatMap(const FlatMap &) = delete;
    FlatMap &operator=(const FlatMap &) = delete;

    FlatMap(FlatMap &&other) noexcept
        : ctrl_(std::move(other.ctrl_)), slots_(std::move(other.slots_)), cap_(other.cap_),
          mask_(other.mask_), live_(other.live_) {
        other.cap_ = 0;
        other.mask_ = 0;
        other.live_ = 0;
    }

    FlatMap &operator=(FlatMap &&other) noexcept {
        if (this != &other) {
            destroy_all();
            ctrl_ = std::move(other.ctrl_);
            slots_ = std::move(other.slots_);
            cap_ = other.cap_;
            mask_ = other.mask_;
            live_ = other.live_;
            other.cap_ = 0;
            other.mask_ = 0;
            other.live_ = 0;
        }
        return *this;
    }

    template <bool IsConst> class basic_iterator {
    public:
        using map_type = std::conditional_t<IsConst, const FlatMap, FlatMap>;
        using reference = std::conditional_t<IsConst, const value_type &, value_type &>;
        using pointer = std::conditional_t<IsConst, const value_type *, value_type *>;

        basic_iterator() = default;

        reference operator*() const { return *node(); }
        pointer operator->() const { return node(); }

        basic_iterator &operator++() {
            ++idx_;
            map_->skip_empty(idx_);
            return *this;
        }
        basic_iterator operator++(int) {
            basic_iterator copy = *this;
            ++*this;
            return copy;
        }

        // Only iterators into the same map are compared, as with any
        // container; the end iterator is one with idx_ == cap_.
        bool operator==(const basic_iterator &other) const { return idx_ == other.idx_; }

    private:
        friend class FlatMap;
        basic_iterator(map_type *map, size_t idx) : map_(map), idx_(idx) {}

        pointer node() const {
            if constexpr (IsConst) {
                return FlatMap::slot_pair(static_cast<const Slot *>(map_->slots_.get()), idx_);
            } else {
                return FlatMap::slot_pair(map_->slots_.get(), idx_);
            }
        }

        map_type *map_ = nullptr;
        size_t idx_ = 0;
    };

    using iterator = basic_iterator<false>;
    using const_iterator = basic_iterator<true>;

    iterator begin() {
        size_t idx = 0;
        skip_empty(idx);
        return iterator(this, idx);
    }
    iterator end() { return iterator(this, cap_); }
    const_iterator begin() const {
        size_t idx = 0;
        skip_empty(idx);
        return const_iterator(this, idx);
    }
    const_iterator end() const { return const_iterator(this, cap_); }

    size_t size() const { return live_; }
    bool empty() const { return live_ == 0; }

    iterator find(const K &key) {
        const size_t h = Hash{}(key);
        return iterator(this, find_index_with_hash(key, h));
    }

    const_iterator find(const K &key) const {
        const size_t h = Hash{}(key);
        return const_iterator(this, find_index_with_hash(key, h));
    }

    bool contains(const K &key) const { return find_index_with_hash(key, Hash{}(key)) != cap_; }

    /// Insert the key or overwrite its mapped value in place. Same contract as
    /// std::unordered_map::insert_or_assign.
    template <typename M> iterator insert_or_assign(const K &key, M &&value) {
        const size_t h = Hash{}(key);
        const size_t found = find_index_with_hash(key, h);
        if (found != cap_) {
            slot_pair(slots_.get(), found)->second = std::forward<M>(value);
            return iterator(this, found);
        }
        ensure_for_insert();
        const size_t idx = find_empty_slot(ctrl_.get(), mask_, h);
        ::new (static_cast<void *>(slot_pair(slots_.get(), idx)))
            value_type(key, std::forward<M>(value));
        set_ctrl(idx, tag_of(h));
        ++live_;
        return iterator(this, idx);
    }

    size_t erase(const K &key) {
        const size_t h = Hash{}(key);
        const size_t idx = find_index_with_hash(key, h);
        if (idx == cap_) {
            return 0;
        }
        erase_at(idx);
        return 1;
    }

    iterator erase(iterator it) {
        const size_t idx = it.idx_;
        erase_at(idx);
        size_t next = idx;
        skip_empty(next);
        return iterator(this, next);
    }

    /// Destroy every element and mark the slots empty; capacity is kept.
    void clear() {
        if (cap_ != 0) {
            for (size_t i = 0; i < cap_; ++i) {
                if (ctrl_[i] != kEmpty) {
                    std::destroy_at(slot_pair(slots_.get(), i));
                }
            }
            std::memset(ctrl_.get(), kEmpty, cap_ + kGroup);
            live_ = 0;
        }
    }

private:
    // Control byte values. Full slots hold tag_of(hash) in 0..0x7F; 0xFF is
    // the empty marker (hashbrown's EMPTY, with the same choice that a full
    // tag's high bit is clear so it can never equal EMPTY).
    static constexpr uint8_t kEmpty = 0xFF;
    static constexpr size_t kGroup = 16;

    // One slot's storage, aligned for value_type and constructed only while
    // the control byte is not kEmpty. std::pair<K, V> is not trivially
    // default-constructible in general (and constructing one per bucket would
    // run V's default constructor across the table), so the bytes are raw.
    struct alignas(alignof(value_type)) Slot {
        unsigned char bytes[sizeof(value_type)];
    };

    static value_type *slot_pair(Slot *slots, size_t idx) {
        return std::launder(reinterpret_cast<value_type *>(slots[idx].bytes));
    }
    static const value_type *slot_pair(const Slot *slots, size_t idx) {
        return std::launder(reinterpret_cast<const value_type *>(slots[idx].bytes));
    }

    static uint8_t tag_of(size_t h) { return static_cast<uint8_t>(h >> (sizeof(size_t) * 8 - 7)); }

    // Bitmask of the 16 bytes at p equal to v.
    static uint32_t mask_eq16(const uint8_t *p, uint8_t v) {
#if defined(__SSE2__)
        __m128i chunk;
        std::memcpy(&chunk, p, sizeof(chunk));
        const __m128i cmp = _mm_cmpeq_epi8(chunk, _mm_set1_epi8(static_cast<char>(v)));
        return static_cast<uint32_t>(_mm_movemask_epi8(cmp));
#else
        uint32_t mask = 0;
        for (unsigned i = 0; i < kGroup; ++i) {
            if (p[i] == v) {
                mask |= (1u << i);
            }
        }
        return mask;
#endif
    }

    // Writes a slot's control byte and keeps the trailing 16-byte mirror of
    // the first group in sync (see the trailer fill in rehash_alloc).
    static void set_ctrl_at(uint8_t *ctrl, size_t cap, size_t idx, uint8_t v) {
        ctrl[idx] = v;
        if (idx < kGroup) {
            ctrl[cap + idx] = v;
        }
    }

    void set_ctrl(size_t idx, uint8_t v) { set_ctrl_at(ctrl_.get(), cap_, idx, v); }

    void skip_empty(size_t &idx) const {
        while (idx < cap_ && ctrl_[idx] == kEmpty) {
            ++idx;
        }
    }

    size_t find_index_with_hash(const K &key, size_t h) const {
        if (cap_ == 0) {
            return 0; // == cap_: an empty map has no slot to return
        }
        const uint8_t tag = tag_of(h);
        size_t pos = h & mask_;
        for (;;) {
            const uint8_t *group = ctrl_.get() + pos;
            uint32_t matches = mask_eq16(group, tag);
            const uint32_t empties = mask_eq16(group, kEmpty);
            while (matches != 0) {
                const unsigned off = static_cast<unsigned>(std::countr_zero(matches));
                const size_t idx = (pos + off) & mask_;
                if (Eq{}(slot_pair(slots_.get(), idx)->first, key)) {
                    return idx;
                }
                matches &= matches - 1;
            }
            if (empties != 0) {
                return cap_;
            }
            pos = (pos + kGroup) & mask_;
        }
    }

    // First empty slot on the probe path from h's home bucket. Linear probing
    // guarantees an empty slot exists (load never exceeds 7/8).
    static size_t find_empty_slot(const uint8_t *ctrl, size_t mask, size_t h) {
        size_t pos = h & mask;
        for (;;) {
            const uint32_t empties = mask_eq16(ctrl + pos, kEmpty);
            if (empties != 0) {
                const unsigned off = static_cast<unsigned>(std::countr_zero(empties));
                return (pos + off) & mask;
            }
            pos = (pos + kGroup) & mask;
        }
    }

    void ensure_for_insert() {
        if (cap_ == 0) {
            rehash_alloc(kGroup);
            return;
        }
        // Keep live <= 7/8 * cap: at most 14 of 16, so at least two empty
        // slots per table and the probe always terminates.
        if ((live_ + 1) * 8 > cap_ * 7) {
            rehash_alloc(cap_ * 2);
        }
    }

    void rehash_alloc(size_t new_cap) {
        // new_cap is a power of two >= kGroup. The 16 trailer bytes after the
        // real capacity mirror ctrl[0..16) (built incrementally via
        // set_ctrl_at), so a 16-byte group load starting at any real slot
        // reads the same bytes the load at the wrapped position would.
        std::unique_ptr<uint8_t[]> new_ctrl(new uint8_t[new_cap + kGroup]);
        std::memset(new_ctrl.get(), kEmpty, new_cap + kGroup);
        std::unique_ptr<Slot[]> new_slots(new Slot[new_cap]);
        const size_t new_mask = new_cap - 1;
        for (size_t i = 0; i < cap_; ++i) {
            if (ctrl_[i] == kEmpty) {
                continue;
            }
            value_type *kv = slot_pair(slots_.get(), i);
            const size_t h = Hash{}(kv->first);
            const size_t idx = find_empty_slot(new_ctrl.get(), new_mask, h);
            ::new (static_cast<void *>(slot_pair(new_slots.get(), idx))) value_type(std::move(*kv));
            std::destroy_at(kv);
            set_ctrl_at(new_ctrl.get(), new_cap, idx, tag_of(h));
        }
        ctrl_ = std::move(new_ctrl);
        slots_ = std::move(new_slots);
        cap_ = new_cap;
        mask_ = new_mask;
    }

    void erase_at(size_t idx) {
        std::destroy_at(slot_pair(slots_.get(), idx));
        --live_;
        // Backward shift: walk the slots after the hole while they are full;
        // move each entry back into the hole if its home bucket means the
        // hole lies on its probe path (cyclic distance from home to hole is
        // shorter than to its current slot), otherwise leave it in place and
        // keep the hole open for the next candidate. The stale control byte
        // at the hole is never read before it is overwritten or cleared.
        size_t hole = idx;
        size_t next = (hole + 1) & mask_;
        while (ctrl_[next] != kEmpty) {
            value_type *kv = slot_pair(slots_.get(), next);
            const size_t home = Hash{}(kv->first) & mask_;
            const size_t dist_next = (next - home) & mask_;
            const size_t dist_hole = (hole - home) & mask_;
            if (dist_hole < dist_next) {
                value_type *dst = slot_pair(slots_.get(), hole);
                ::new (static_cast<void *>(dst)) value_type(std::move(*kv));
                std::destroy_at(kv);
                set_ctrl(hole, ctrl_[next]);
                hole = next;
            }
            next = (next + 1) & mask_;
        }
        set_ctrl(hole, kEmpty);
    }

    void destroy_all() {
        if (cap_ != 0) {
            for (size_t i = 0; i < cap_; ++i) {
                if (ctrl_[i] != kEmpty) {
                    std::destroy_at(slot_pair(slots_.get(), i));
                }
            }
        }
        slots_.reset();
        ctrl_.reset();
        cap_ = 0;
        mask_ = 0;
        live_ = 0;
    }

    std::unique_ptr<uint8_t[]> ctrl_;
    std::unique_ptr<Slot[]> slots_;
    size_t cap_ = 0;
    size_t mask_ = 0;
    size_t live_ = 0;
};

} // namespace ovl
