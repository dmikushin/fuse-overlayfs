// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the #[cfg(test)] module of src/sys/io.rs. Test names are the Rust
// names verbatim (PLAN section 6: every Rust #[test] exists as a TEST() with the
// same name).
//
// Rust used tempfile::NamedTempFile; here the equivalent is mkstemp in TMPDIR,
// removed by ~TempFile whatever the test does.

#include "sys/io.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "sys/fs.hpp"

namespace {

class TempFile {
public:
    TempFile() {
        const char *tmpdir = ::getenv("TMPDIR");
        std::string tmpl = std::string(tmpdir != nullptr && *tmpdir != '\0' ? tmpdir : "/tmp") +
                           "/ovl_sysio_XXXXXX";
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

} // namespace

TEST(SysIo, test_pread_pwrite_roundtrip) {
    TempFile tmp;
    ASSERT_GE(tmp.fd(), 0);
    int fd = tmp.fd();
    const std::string data = "hello world";

    auto written = ovl::sys::pwrite(fd, data, 0);
    ASSERT_TRUE(written.has_value());
    ASSERT_EQ(*written, data.size());

    std::vector<uint8_t> buf(data.size(), 0);
    auto read_count = ovl::sys::pread(fd, buf, 0);
    ASSERT_TRUE(read_count.has_value());
    ASSERT_EQ(*read_count, data.size());
    ASSERT_EQ(std::string(buf.begin(), buf.end()), data);
}

TEST(SysIo, test_fsync) {
    TempFile tmp;
    ASSERT_GE(tmp.fd(), 0);
    ASSERT_TRUE(ovl::sys::fsync(tmp.fd()).has_value());
}

TEST(SysIo, test_ftruncate) {
    TempFile tmp;
    ASSERT_GE(tmp.fd(), 0);
    int fd = tmp.fd();
    const std::string data = "hello world";
    auto written = ovl::sys::write(fd, data);
    ASSERT_TRUE(written.has_value());
    ASSERT_EQ(*written, data.size());

    ASSERT_TRUE(ovl::sys::ftruncate(fd, 5).has_value());
    auto st = ovl::sys::fstat(fd);
    ASSERT_TRUE(st.has_value());
    ASSERT_EQ(st->st_size, 5);
}

TEST(SysIo, test_lseek) {
    TempFile tmp;
    ASSERT_GE(tmp.fd(), 0);
    int fd = tmp.fd();
    auto written = ovl::sys::write(fd, std::string_view("hello world"));
    ASSERT_TRUE(written.has_value());

    auto pos = ovl::sys::lseek(fd, 0, SEEK_END);
    ASSERT_TRUE(pos.has_value());
    ASSERT_EQ(*pos, 11);
}

TEST(SysIo, test_copy_file_range) {
    TempFile src;
    ASSERT_GE(src.fd(), 0);
    const std::string data = "copy this data";
    auto written = ovl::sys::write(src.fd(), data);
    ASSERT_TRUE(written.has_value());
    ASSERT_EQ(*written, data.size());

    TempFile dst;
    ASSERT_GE(dst.fd(), 0);
    int64_t off_in = 0;
    int64_t off_out = 0;
    auto result = ovl::sys::copy_file_range(src.fd(), &off_in, dst.fd(), &off_out, 14);
    // copy_file_range may fail on some filesystems (e.g. tmpfs), that's OK
    if (result.has_value()) {
        ASSERT_EQ(*result, 14u);
    }
}

TEST(SysIo, test_read_write) {
    TempFile tmp;
    ASSERT_GE(tmp.fd(), 0);
    int fd = tmp.fd();
    const std::string data = "test data";

    auto n = ovl::sys::write(fd, data);
    ASSERT_TRUE(n.has_value());
    ASSERT_EQ(*n, data.size());

    ASSERT_TRUE(ovl::sys::lseek(fd, 0, SEEK_SET).has_value());
    std::vector<uint8_t> buf(data.size(), 0);
    auto read_count = ovl::sys::read(fd, buf);
    ASSERT_TRUE(read_count.has_value());
    ASSERT_EQ(*read_count, data.size());
    ASSERT_EQ(std::string(buf.begin(), buf.end()), data);
}
