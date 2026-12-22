// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/notify.rs, the encoders. Each one fills its struct in fuser's
// order; the tests in tests/unit/fuse_ll_notify_test.cpp are fuser's own
// #[test] byte vectors, ported with the same names.

#include "fuse/ll/notify.hpp"

namespace ovl::fuse::ll {

namespace {

// fuser: the TryFromIntError of a name/data length that does not fit in u32.
bool fits_u32(size_t len) { return len <= size_t(UINT32_MAX); }

} // namespace

size_t Notification::payload_len() const {
    switch (kind_) {
    case Kind::Bare:
        return buf_.len();
    case Kind::WithData:
        return buf_.len() + data_.size();
    case Kind::WithName:
        return buf_.len() + data_.size() + 1; // +1 because we need to NUL-terminate the name
    }
    return buf_.len();
}

std::expected<Notification, int> Notification::new_inval_entry(INodeNo parent,
                                                               std::string_view name) {
    if (!fits_u32(name.size())) {
        return std::unexpected(EOVERFLOW);
    }
    abi::fuse_notify_inval_entry_out r{};
    r.parent = uint64_t(parent);
    r.namelen = uint32_t(name.size());
    r.padding = 0;
    return from_struct_with_name(r, name);
}

Notification Notification::new_inval_inode(INodeNo ino, int64_t offset, int64_t len) {
    abi::fuse_notify_inval_inode_out r{};
    r.ino = uint64_t(ino);
    r.off = offset;
    r.len = len;
    return from_struct(r);
}

Notification Notification::new_retrieve(uint64_t unique, INodeNo ino, uint64_t offset,
                                        uint32_t size) {
    abi::fuse_notify_retrieve_out r{};
    r.notify_unique = unique;
    r.nodeid = uint64_t(ino);
    r.offset = offset;
    r.size = size;
    return from_struct(r);
}

std::expected<Notification, int> Notification::new_store(INodeNo ino, uint64_t offset,
                                                         std::string_view data) {
    if (!fits_u32(data.size())) {
        return std::unexpected(EOVERFLOW);
    }
    abi::fuse_notify_store_out r{};
    r.nodeid = uint64_t(ino);
    r.offset = offset;
    r.size = uint32_t(data.size());
    r.padding = 0;
    return from_struct_with_data(r, data);
}

std::expected<Notification, int> Notification::new_delete(INodeNo parent, INodeNo child,
                                                          std::string_view name) {
    if (!fits_u32(name.size())) {
        return std::unexpected(EOVERFLOW);
    }
    abi::fuse_notify_delete_out r{};
    r.parent = uint64_t(parent);
    r.child = uint64_t(child);
    r.namelen = uint32_t(name.size());
    r.padding = 0;
    return from_struct_with_name(r, name);
}

Notification Notification::new_poll(::ovl::fuse::PollHandle kh) {
    abi::fuse_notify_poll_wakeup_out r{};
    r.kh = kh.v;
    return from_struct(r);
}

} // namespace ovl::fuse::ll
