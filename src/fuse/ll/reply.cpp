// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/reply.rs, the encoders. Every struct field is filled in
// fuser's order and the payload is byte for byte what fuser writes; the tests
// in tests/unit/fuse_ll_reply_test.cpp are fuser's own #[test] byte vectors,
// ported with the same names.

#include "fuse/ll/reply.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cstring>
#include <iterator>

namespace ovl::fuse::ll {

namespace {

// fuser: Duration::as_secs (std::time::Duration)
uint64_t duration_secs(Duration d) {
    return uint64_t(std::chrono::duration_cast<std::chrono::seconds>(d).count());
}

// fuser: Duration::subsec_nanos (std::time::Duration)
uint32_t duration_subsec_nanos(Duration d) {
    return uint32_t((d - std::chrono::duration_cast<std::chrono::seconds>(d)).count());
}

std::string_view as_bytes(const void *data, size_t len) {
    return std::string_view(static_cast<const char *>(data), len);
}

} // namespace

// ---------------------------------------------------------------------------
// ResponseBuf: SmallVec<[u8; INLINE_DATA_THRESHOLD]>
// ---------------------------------------------------------------------------

ResponseBuf::ResponseBuf(std::string_view data) : len_(data.size()) {
    if (len_ <= INLINE_DATA_THRESHOLD) {
        std::memcpy(inline_.data(), data.data(), len_);
    } else {
        heap_.assign(data.data(), data.size());
        on_heap_ = true;
    }
}

ResponseBuf::ResponseBuf(std::string &&data) : len_(data.size()) {
    if (len_ <= INLINE_DATA_THRESHOLD) {
        std::memcpy(inline_.data(), data.data(), len_);
    } else {
        heap_ = std::move(data); // fuser: ResponseBuf::from_vec(data) takes the buffer
        on_heap_ = true;
    }
}

ResponseBuf::ResponseBuf(ResponseBuf &&other) noexcept
    : inline_(other.inline_), len_(other.len_), heap_(std::move(other.heap_)),
      on_heap_(other.on_heap_) {
    other.len_ = 0;
    other.on_heap_ = false;
}

ResponseBuf &ResponseBuf::operator=(ResponseBuf &&other) noexcept {
    if (this != &other) {
        inline_ = other.inline_;
        len_ = other.len_;
        heap_ = std::move(other.heap_);
        on_heap_ = other.on_heap_;
        other.len_ = 0;
        other.on_heap_ = false;
    }
    return *this;
}

void ResponseBuf::move_to_heap() {
    heap_.assign(reinterpret_cast<const char *>(inline_.data()), len_);
    on_heap_ = true;
}

void ResponseBuf::reserve(size_t additional) {
    if (len_ + additional > INLINE_DATA_THRESHOLD && !on_heap_) {
        move_to_heap();
    }
    if (on_heap_) {
        heap_.reserve(len_ + additional);
    }
}

void ResponseBuf::extend_from_slice(std::string_view data) {
    // The destination is decided by on_heap_ FIRST: a buffer that reserve()
    // already moved to the heap has len_ 0 with on_heap_ true, and a small
    // append must join the heap, or it is written into the unused inline array
    // and silently lost (measured: a directory entry whose 24-byte fuse_dirent
    // header went missing that way).
    if (!on_heap_ && len_ + data.size() <= INLINE_DATA_THRESHOLD) {
        std::memcpy(inline_.data() + len_, data.data(), data.size());
    } else {
        if (!on_heap_) {
            move_to_heap();
        }
        heap_.append(data);
    }
    len_ += data.size();
}

void ResponseBuf::resize(size_t new_len, uint8_t value) {
    if (new_len <= len_) {
        len_ = new_len;
        if (on_heap_) {
            heap_.resize(new_len);
        }
        return;
    }
    if (!on_heap_ && new_len <= INLINE_DATA_THRESHOLD) {
        std::memset(inline_.data() + len_, value, new_len - len_);
    } else {
        if (!on_heap_) {
            move_to_heap();
        }
        heap_.resize(new_len, static_cast<char>(value));
    }
    len_ = new_len;
}

std::span<const uint8_t> ResponseBuf::bytes() const {
    if (on_heap_) {
        return {reinterpret_cast<const uint8_t *>(heap_.data()), len_};
    }
    return {inline_.data(), len_};
}

// ---------------------------------------------------------------------------
// The simple responses
// ---------------------------------------------------------------------------

// fuser: ResponseSlice::payload -> Option<[IoSlice; 1]>, None for an empty slice
void ResponseSlice::payload(IosliceSink &out) const {
    if (!data_.empty()) {
        out.push(data_.data(), data_.size());
    }
}

// ---------------------------------------------------------------------------
// ResponseStruct named constructors (fuser ll/reply.rs 92-251)
// ---------------------------------------------------------------------------

ResponseStruct<abi::fuse_entry_out>
ResponseStruct<abi::fuse_entry_out>::new_entry(INodeNo ino, Generation generation, const Attr &attr,
                                               Duration attr_ttl, Duration entry_ttl) {
    abi::fuse_entry_out out{};
    out.nodeid = uint64_t(ino);
    out.generation = uint64_t(generation);
    out.entry_valid = duration_secs(entry_ttl);
    out.attr_valid = duration_secs(attr_ttl);
    out.entry_valid_nsec = duration_subsec_nanos(entry_ttl);
    out.attr_valid_nsec = duration_subsec_nanos(attr_ttl);
    out.attr = attr.attr;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_attr_out> ResponseStruct<abi::fuse_attr_out>::new_attr(Duration ttl,
                                                                                const Attr &attr) {
    abi::fuse_attr_out out{};
    out.attr_valid = duration_secs(ttl);
    out.attr_valid_nsec = duration_subsec_nanos(ttl);
    out.dummy = 0;
    out.attr = attr.attr;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_open_out>
ResponseStruct<abi::fuse_open_out>::new_open(FileHandle fh, FopenFlags flags, uint32_t backing_id) {
    abi::fuse_open_out out{};
    out.fh = uint64_t(fh);
    out.open_flags = flags.bits();
    out.backing_id = backing_id;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_lk_out> ResponseStruct<abi::fuse_lk_out>::new_lock(const Lock &lock) {
    abi::fuse_lk_out out{};
    out.lk.start = lock.range.first;
    out.lk.end = lock.range.second;
    out.lk.typ = lock.typ;
    out.lk.pid = lock.pid;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_bmap_out> ResponseStruct<abi::fuse_bmap_out>::new_bmap(uint64_t block) {
    abi::fuse_bmap_out out{};
    out.block = block;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_write_out>
ResponseStruct<abi::fuse_write_out>::new_write(uint32_t written) {
    abi::fuse_write_out out{};
    out.size = written;
    out.padding = 0;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_statfs_out>
ResponseStruct<abi::fuse_statfs_out>::new_statfs(uint64_t blocks, uint64_t bfree, uint64_t bavail,
                                                 uint64_t files, uint64_t ffree, uint32_t bsize,
                                                 uint32_t namelen, uint32_t frsize) {
    abi::fuse_statfs_out out{};
    out.st.blocks = blocks;
    out.st.bfree = bfree;
    out.st.bavail = bavail;
    out.st.files = files;
    out.st.ffree = ffree;
    out.st.bsize = bsize;
    out.st.namelen = namelen;
    out.st.frsize = frsize;
    out.st.padding = 0;
    std::fill(std::begin(out.st.spare), std::end(out.st.spare), 0);
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_create_out>
ResponseStruct<abi::fuse_create_out>::new_create(Duration ttl, const Attr &attr,
                                                 Generation generation, FileHandle fh,
                                                 FopenFlags flags, uint32_t backing_id) {
    abi::fuse_create_out out{};
    out.entry_out.nodeid = uint64_t(attr.attr.ino);
    out.entry_out.generation = uint64_t(generation);
    out.entry_out.entry_valid = duration_secs(ttl);
    out.entry_out.attr_valid = duration_secs(ttl);
    out.entry_out.entry_valid_nsec = duration_subsec_nanos(ttl);
    out.entry_out.attr_valid_nsec = duration_subsec_nanos(ttl);
    out.entry_out.attr = attr.attr;
    out.open_out.fh = uint64_t(fh);
    out.open_out.open_flags = flags.bits();
    out.open_out.backing_id = backing_id;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_poll_out>
ResponseStruct<abi::fuse_poll_out>::new_poll(PollEvents revents) {
    abi::fuse_poll_out out{};
    out.revents = revents.bits();
    out.padding = 0;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_getxattr_out>
ResponseStruct<abi::fuse_getxattr_out>::new_xattr_size(uint32_t size) {
    abi::fuse_getxattr_out out{};
    out.size = size;
    out.padding = 0;
    return ResponseStruct(out);
}

ResponseStruct<abi::fuse_lseek_out> ResponseStruct<abi::fuse_lseek_out>::new_lseek(int64_t offset) {
    abi::fuse_lseek_out out{};
    out.offset = offset;
    return ResponseStruct(out);
}

// ---------------------------------------------------------------------------
// ResponseIoctl
// ---------------------------------------------------------------------------

ResponseIoctl::ResponseIoctl(int32_t result, std::span<const struct iovec> iovs) : iovs_(iovs) {
    out_.result = result;
    // these fields are only needed for unrestricted ioctls
    out_.flags = 0;
    out_.in_iovs = 1;
    // C++: fuser does iovs.len().try_into().expect("Too many ioctls"); a slice
    // of more than u32::MAX struct iovec cannot be built.
    out_.out_iovs = uint32_t(iovs_.size());
}

size_t ResponseIoctl::payload_len() const {
    size_t len = sizeof(out_);
    for (const struct iovec &iov : iovs_) {
        len += iov.iov_len;
    }
    return len;
}

void ResponseIoctl::payload(IosliceSink &out) const {
    out.push(&out_, sizeof out_);
    for (const struct iovec &iov : iovs_) {
        out.push(iov.iov_base, iov.iov_len);
    }
}

// ---------------------------------------------------------------------------
// ResponseData
// ---------------------------------------------------------------------------

ResponseData ResponseData::new_data(std::string_view data) {
    return ResponseData(ResponseBuf(data));
}

ResponseData ResponseData::new_data(std::string &&data) {
    return ResponseData(ResponseBuf(std::move(data)));
}

ResponseData ResponseData::new_directory(EntListBuf list) {
    // fuser: assert!(list.buf.len() <= list.max_size) -- EntListBuf::push
    // enforces it, so there is nothing left to check here.
    return ResponseData(std::move(list.buf_));
}

ResponseData::ResponseData(DirEntList &&list) : buf_(std::move(list.buf_.buf_)) {}

ResponseData::ResponseData(DirEntPlusList &&list) : buf_(std::move(list.buf_.buf_)) {}

// fuser: ResponseData::payload -> Option<[IoSlice; 1]>, None when empty
void ResponseData::payload(IosliceSink &out) const {
    if (!buf_.is_empty()) {
        const std::span<const uint8_t> bytes = buf_.bytes();
        out.push(bytes.data(), bytes.size());
    }
}

// ---------------------------------------------------------------------------
// Attribute encoding
// ---------------------------------------------------------------------------

// Some platforms like Linux x86_64 have mode_t = u32, and lint warns of a trivial_numeric_casts.
// But others like macOS x86_64 have mode_t = u16, requiring a typecast.  So, just silence lint.
/// Returns the mode for a given file kind and permission
uint32_t mode_from_kind_and_perm(FileType kind, uint16_t perm) {
    uint32_t type = 0;
    switch (kind) {
    case FileType::NamedPipe:
        type = S_IFIFO;
        break;
    case FileType::CharDevice:
        type = S_IFCHR;
        break;
    case FileType::BlockDevice:
        type = S_IFBLK;
        break;
    case FileType::Directory:
        type = S_IFDIR;
        break;
    case FileType::RegularFile:
        type = S_IFREG;
        break;
    case FileType::Symlink:
        type = S_IFLNK;
        break;
    case FileType::Socket:
        type = S_IFSOCK;
        break;
    }
    return type | uint32_t(perm);
}

/// Returns a `fuse_attr` from `FileAttr`
abi::fuse_attr fuse_attr_from_attr(const FileAttr &attr) {
    const auto [atime_secs, atime_nanos] = time_from_system_time(attr.atime);
    const auto [mtime_secs, mtime_nanos] = time_from_system_time(attr.mtime);
    const auto [ctime_secs, ctime_nanos] = time_from_system_time(attr.ctime);

    abi::fuse_attr out{};
    out.ino = uint64_t(attr.ino);
    out.size = attr.size;
    out.blocks = attr.blocks;
    out.atime = atime_secs;
    out.mtime = mtime_secs;
    out.ctime = ctime_secs;
    out.atimensec = atime_nanos;
    out.mtimensec = mtime_nanos;
    out.ctimensec = ctime_nanos;
    out.mode = mode_from_kind_and_perm(attr.kind, attr.perm);
    out.nlink = attr.nlink;
    out.uid = attr.uid;
    out.gid = attr.gid;
    out.rdev = attr.rdev;
    out.blksize = attr.blksize;
    out.padding = 0;
    return out;
}

// ---------------------------------------------------------------------------
// Directory entry buffers
// ---------------------------------------------------------------------------

bool EntListBuf::push(const std::array<std::string_view, 2> &ent) {
    // fuser: debug_assert!(self.buf.len() % size_of::<u64>() == 0) -- every push
    // pads to 8 bytes, so the invariant holds without checking it.
    const size_t entlen = ent[0].size() + ent[1].size();
    // fuser: entlen.next_multiple_of(size_of::<u64>()) // 64 bit align
    const size_t entsize = (entlen + sizeof(uint64_t) - 1) / sizeof(uint64_t) * sizeof(uint64_t);
    if (buf_.len() + entsize > max_size_) {
        return true;
    }
    buf_.reserve(entsize);
    buf_.extend_from_slice(ent[0]);
    buf_.extend_from_slice(ent[1]);
    const size_t padlen = entsize - entlen;
    buf_.resize(buf_.len() + padlen, 0);
    return false;
}

bool DirEntList::push(const DirEntry &ent) {
    const std::string_view name = ent.name;
    abi::fuse_dirent header{};
    header.ino = uint64_t(ent.ino);
    header.off = uint64_t(ent.offset);
    // C++: fuser does name.len().try_into().expect("Name too long"); a name of
    // more than u32::MAX bytes cannot come from a filesystem.
    header.namelen = uint32_t(name.size());
    header.typ = mode_from_kind_and_perm(ent.kind, 0) >> 12;
    return buf_.push({as_bytes(&header, sizeof header), name});
}

bool DirEntPlusList::push(const DirEntryPlus &x) {
    const std::string_view name = x.name;
    abi::fuse_direntplus header{};
    header.entry_out.nodeid = uint64_t(x.attr.attr.ino);
    header.entry_out.generation = uint64_t(x.generation);
    header.entry_out.entry_valid = duration_secs(x.entry_valid);
    header.entry_out.attr_valid = duration_secs(x.attr_valid);
    header.entry_out.entry_valid_nsec = duration_subsec_nanos(x.entry_valid);
    header.entry_out.attr_valid_nsec = duration_subsec_nanos(x.attr_valid);
    header.entry_out.attr = x.attr.attr;
    header.dirent.ino = uint64_t(x.attr.attr.ino);
    header.dirent.off = uint64_t(x.offset);
    // C++: fuser does name.len().try_into().expect("Name too long"), see push above.
    header.dirent.namelen = uint32_t(name.size());
    header.dirent.typ = x.attr.attr.mode >> 12;
    return buf_.push({as_bytes(&header, sizeof header), name});
}

} // namespace ovl::fuse::ll
