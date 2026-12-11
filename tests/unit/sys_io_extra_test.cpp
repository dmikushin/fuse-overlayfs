// SPDX-License-Identifier: GPL-2.0-or-later
//
// The three I/O wrappers no Rust #[test] covers: sendfile, ficlone and
// ioctl_long. src/sys/io.rs tests only pread/pwrite/read/write/fsync/
// ftruncate/lseek/copy_file_range, so these had no test at all; copyup and the
// ioctl path of overlay.rs call them.
//
// Every errno asserted here was measured on this machine first, on both
// filesystems reachable from the tests (tmpfs for TMPDIR=/tmp, bcachefs for
// TMPDIR=~/scratch), because the two differ exactly where it matters:
//   FICLONE      tmpfs EOPNOTSUPP(95),  bcachefs Ok
//   FS_IOC_GETFLAGS  both Ok; the flag word of a fresh file is 0 on both, and
//                    FS_EXTENT_FL (0x80000) on ext4, so that value is asserted
//                    only as "the file's flags", never as 0
//   ioctl(fd, 0x1234)  both ENOTTY(25)      ioctl(-1, ...)  both EBADF(9)
// The capability-dependent arm (whether FICLONE works) asserts whichever
// outcome the filesystem gives, with the errno it is allowed to give.

#include "sys/io.hpp"

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "sys/fs.hpp"
#include "sys/stdfs.hpp"

namespace {

class TempFile {
public:
    TempFile() {
        const char *tmpdir = ::getenv("TMPDIR");
        std::string tmpl = std::string(tmpdir != nullptr && *tmpdir != '\0' ? tmpdir : "/tmp") +
                           "/ovl_sysio_extra_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        fd_ = ::mkstemp(buf.data());
        if (fd_ >= 0) {
            path_ = buf.data();
        }
    }

    ~TempFile() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        if (!path_.empty()) {
            ::unlink(path_.c_str());
        }
    }

    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;

    int fd() const { return fd_; }

private:
    int fd_ = -1;
    std::string path_;
};

std::string read_all(int fd, size_t len) {
    std::vector<uint8_t> buf(len, 0);
    auto n = ovl::sys::pread(fd, buf, 0);
    if (!n) {
        return {};
    }
    return std::string(buf.begin(), buf.begin() + static_cast<long>(*n));
}

} // namespace

TEST(SysIoExtra, test_sendfile) {
    const std::string data = "hello world";
    TempFile src;
    ASSERT_GE(src.fd(), 0);
    auto written = ovl::sys::write(src.fd(), data);
    ASSERT_TRUE(written.has_value());
    ASSERT_EQ(*written, data.size());
    // sendfile reads the source from its CURRENT offset, so start at 0.
    ASSERT_TRUE(ovl::sys::lseek(src.fd(), 0, SEEK_SET).has_value());

    // nullptr offset: the source's file position advances by the byte count.
    TempFile dst;
    ASSERT_GE(dst.fd(), 0);
    auto n = ovl::sys::sendfile(dst.fd(), src.fd(), nullptr, data.size());
    ASSERT_TRUE(n.has_value());
    ASSERT_EQ(*n, data.size());
    ASSERT_EQ(read_all(dst.fd(), data.size()), data);
    auto pos = ovl::sys::lseek(src.fd(), 0, SEEK_CUR);
    ASSERT_TRUE(pos.has_value());
    ASSERT_EQ(*pos, static_cast<int64_t>(data.size()));

    // An offset pointer is used instead of the file position, and is advanced.
    TempFile dst2;
    ASSERT_GE(dst2.fd(), 0);
    off_t offset = 0;
    auto n2 = ovl::sys::sendfile(dst2.fd(), src.fd(), &offset, data.size());
    ASSERT_TRUE(n2.has_value());
    ASSERT_EQ(*n2, data.size());
    ASSERT_EQ(offset, static_cast<off_t>(data.size()));
    ASSERT_EQ(read_all(dst2.fd(), data.size()), data);
    // The source position did not move under the offset form.
    auto pos2 = ovl::sys::lseek(src.fd(), 0, SEEK_CUR);
    ASSERT_TRUE(pos2.has_value());
    ASSERT_EQ(*pos2, static_cast<int64_t>(data.size()));
}

TEST(SysIoExtra, test_ficlone) {
    // Deterministic error channel: an invalid destination descriptor is EBADF,
    // measured on both filesystems.
    auto bad = ovl::sys::ficlone(-1, -1);
    ASSERT_FALSE(bad.has_value());
    ASSERT_EQ(bad.error().err, EBADF);

    const std::string data = "hello world";
    TempFile src;
    ASSERT_GE(src.fd(), 0);
    ASSERT_TRUE(ovl::sys::write(src.fd(), data).has_value());
    TempFile dst;
    ASSERT_GE(dst.fd(), 0);

    // FICLONE is an ioctl on the DESTINATION with the source as its argument.
    // If the order were swapped the source (opened read-write but this test
    // does not rely on that) would be replaced, not the destination.
    auto cloned = ovl::sys::ficlone(dst.fd(), src.fd());
    if (cloned.has_value()) {
        auto st = ovl::sys::fstat(dst.fd());
        ASSERT_TRUE(st.has_value());
        ASSERT_EQ(st->st_size, static_cast<off_t>(data.size()));
        ASSERT_EQ(read_all(dst.fd(), data.size()), data);
        // The source keeps its content: a swapped argument order would have
        // cloned the empty destination over it.
        ASSERT_EQ(read_all(src.fd(), data.size()), data);
    } else {
        // Measured: tmpfs answers EOPNOTSUPP(95); EXDEV is the other errno a
        // same-filesystem clone can legitimately give.
        ASSERT_TRUE(cloned.error().err == EOPNOTSUPP || cloned.error().err == EXDEV)
            << "ficlone errno " << cloned.error().err;
        // A refused clone leaves the destination untouched.
        auto st = ovl::sys::fstat(dst.fd());
        ASSERT_TRUE(st.has_value());
        ASSERT_EQ(st->st_size, 0);
    }
}

TEST(SysIoExtra, test_ioctl_long) {
    TempFile file;
    ASSERT_GE(file.fd(), 0);

    // FS_IOC_GETFLAGS fills in the inode flags, and the caller zeroes the value
    // first exactly as the Rust ioctl path does (overlay.rs:5211
    // `let mut val: libc::c_long = 0`), because the reply is the whole c_long
    // (`val.to_ne_bytes()`).
    //
    // The VALUE is the filesystem's i_flags, not a property of this wrapper: a
    // fresh file reports 0 on tmpfs and on bcachefs (this machine), and
    // FS_EXTENT_FL (0x80000, 524288) on ext4, which keeps EXT4_EXTENTS_FL in
    // the i_flags of every inode it creates. GitHub Actions' ubuntu-latest
    // failed with exactly 524288 (run 48869792432): its TMPDIR is on a
    // filesystem that keeps the extents flag, as ext4 does, and "a fresh file
    // has no flags" only held on the filesystems this test was written on.
    // What holds everywhere is that the ioctl reports the file's flags and
    // writes exactly the low 4 bytes of the c_long, and that is what is
    // asserted here.
    long flags = 0;
    auto got = ovl::sys::ioctl_long(file.fd(), FS_IOC_GETFLAGS, &flags);
    if (!got.has_value()) {
        // A filesystem without the ioctl answers ENOTTY, the only other
        // outcome allowed here.
        ASSERT_EQ(got.error().err, ENOTTY);
    } else {
        ASSERT_EQ(flags >> 32, 0L) << "GETFLAGS wrote past the 4-byte flag word";
        const long fresh = flags;

        // Only the low half is written: a caller value of -1 comes back as the
        // flag word in the low half and -1 in the high half (measured:
        // -4294967296 on tmpfs and on bcachefs, where the fresh flag word is 0;
        // -4294443008 = -2^32 + 0x80000 on ext4, whose fresh flag word is
        // 0x80000). That is why the Rust call site zeroes the value before a
        // GET: the flag word must be zero-extended.
        long pattern = -1;
        auto got_pattern = ovl::sys::ioctl_long(file.fd(), FS_IOC_GETFLAGS, &pattern);
        ASSERT_TRUE(got_pattern.has_value());
        ASSERT_EQ(pattern, (fresh & 0xffffffffL) | ~0xffffffffL);
    }

    // An unknown command on a regular file is ENOTTY, measured on both
    // filesystems: this is the error channel ioctl_long must report, not a
    // silently dropped failure. The value passed in is not touched.
    long val = 5;
    auto unknown = ovl::sys::ioctl_long(file.fd(), 0x1234UL, &val);
    ASSERT_FALSE(unknown.has_value());
    ASSERT_EQ(unknown.error().err, ENOTTY);
    ASSERT_EQ(val, 5);

    // An invalid descriptor is EBADF, measured.
    auto bad_fd = ovl::sys::ioctl_long(-1, FS_IOC_GETFLAGS, &flags);
    ASSERT_FALSE(bad_fd.has_value());
    ASSERT_EQ(bad_fd.error().err, EBADF);
}
