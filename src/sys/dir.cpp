// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe directory iteration wrapper around libc DIR*.
// Encapsulates all unsafe DIR* operations.

#include "sys/dir.hpp"

#include <unistd.h>

#include "error.hpp"
#include "sys/mod.hpp"

namespace ovl::sys {

DirStream::DirStream(DIR *dir) noexcept : dir_(dir) {}

// C++: the Rust type has no move constructor to write by hand (ownership moves
// implicitly); a moved-from DirStream here holds dir_ == nullptr and closedir()
// is not called on it.
DirStream::DirStream(DirStream &&other) noexcept : dir_(other.dir_) { other.dir_ = nullptr; }

DirStream &DirStream::operator=(DirStream &&other) noexcept {
    if (this != &other) {
        if (dir_ != nullptr) {
            ::closedir(dir_);
        }
        dir_ = other.dir_;
        other.dir_ = nullptr;
    }
    return *this;
}

DirStream::~DirStream() {
    // SAFETY: self.dir is a valid DIR* that we own; closedir releases it.
    if (dir_ != nullptr) {
        ::closedir(dir_);
    }
}

// Open a directory from an OwnedFd using fdopendir.
// Takes ownership of the fd (fdopendir takes ownership of the fd).
std::expected<DirStream, FsError> DirStream::from_fd(UniqueFd fd) {
    int raw = fd.into_raw();
    // SAFETY: raw is a valid fd from OwnedFd. fdopendir takes ownership.
    DIR *dir = ::fdopendir(raw);
    if (dir == nullptr) {
        // fdopendir failed, we need to close the fd ourselves
        // SAFETY: raw is still a valid fd since fdopendir failed.
        ::close(raw);
        return std::unexpected(FsError::last());
    }
    return DirStream(dir);
}

// Open a directory from a raw fd. The raw fd is duplicated first
// so we don't take ownership of the caller's fd.
std::expected<DirStream, FsError> DirStream::from_raw_fd(int fd) {
    // SAFETY: fd is a valid open file descriptor; dup returns a new fd.
    int dup_fd = ::dup(fd);
    if (dup_fd < 0) {
        return std::unexpected(FsError::last());
    }
    // SAFETY: dup_fd is a valid fd from dup(). fdopendir takes ownership.
    DIR *dir = ::fdopendir(dup_fd);
    if (dir == nullptr) {
        // SAFETY: dup_fd is still valid since fdopendir failed.
        ::close(dup_fd);
        return std::unexpected(FsError::last());
    }
    return DirStream(dir);
}

// Read the next directory entry. Returns None at end of directory.
std::optional<RawDirEntry> DirStream::next_entry() {
    // SAFETY: self.dir is a valid DIR* maintained by this struct's invariant.
    struct dirent *entry = ::readdir(dir_);
    if (entry == nullptr) {
        return std::nullopt;
    }
    // SAFETY: d_name is a null-terminated C string in the dirent; the std::string
    // constructed from it stops at the same NUL CStr::to_bytes() stopped at.
    RawDirEntry out;
    out.name = std::string(entry->d_name);
    out.ino = static_cast<uint64_t>(entry->d_ino);
    out.dtype = static_cast<uint8_t>(entry->d_type);
    return out;
}

} // namespace ovl::sys
