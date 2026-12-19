#ifdef WIN32
#include <fcntl.h> // Needed for `O_CREAT` and `O_RDWR` on Win32.
#else
#include <sys/file.h>

#endif

#include "source/common/api/os_sys_calls_impl.h"

#include "test/test_common/environment.h"

#include "gtest/gtest.h"

namespace Envoy {

// Test happy path for `open`, `pwrite`, `pread`, `fstat`, `close`, `stat` and `unlink`.
TEST(OsSyscallsTest, OpenPwritePreadFstatCloseStatUnlink) {
  auto& os_syscalls = Api::OsSysCallsSingleton::get();
  std::string path{TestEnvironment::temporaryPath("envoy_test")};
  TestEnvironment::createPath(path);
  std::string file_path = path + "/file";
  absl::string_view file_contents = "12345";
// Test `open`
#ifdef WIN32
  int pmode = _S_IWRITE | _S_IREAD;
#else
  int pmode = S_IRUSR | S_IWUSR;
#endif
  Api::SysCallIntResult open_result = os_syscalls.open(file_path.c_str(), O_CREAT | O_RDWR, pmode);
  EXPECT_NE(open_result.return_value_, -1);
  EXPECT_EQ(open_result.errno_, 0);
  os_fd_t fd = open_result.return_value_;
#ifdef WIN32
  // `pwrite` and `pread` are not supported. Just write some bytes so we can still test stat.
  EXPECT_EQ(file_contents.size(), ::_write(fd, file_contents.data(), file_contents.size()));
#else
  // Test `pwrite`
  Api::SysCallSizeResult write_result =
      os_syscalls.pwrite(fd, file_contents.data(), file_contents.size(), 0);
  EXPECT_EQ(write_result.return_value_, file_contents.size());
  EXPECT_EQ(write_result.errno_, 0);
  // Test `pread`
  char read_buffer[5];
  Api::SysCallSizeResult read_result = os_syscalls.pread(fd, read_buffer, sizeof(read_buffer), 0);
  EXPECT_EQ(read_result.return_value_, sizeof(read_buffer));
  EXPECT_EQ(read_result.errno_, 0);
  absl::string_view read_buffer_view{read_buffer, sizeof(read_buffer)};
  EXPECT_EQ(file_contents, read_buffer_view);
#endif
  // Test `fstat`
  struct stat fstat_value;
  Api::SysCallIntResult fstat_result = os_syscalls.fstat(fd, &fstat_value);
  EXPECT_EQ(fstat_result.return_value_, 0);
  EXPECT_EQ(fstat_result.errno_, 0);
  EXPECT_EQ(fstat_value.st_size, file_contents.size());
  // Test `close`
  Api::SysCallIntResult close_result = os_syscalls.close(fd);
  EXPECT_EQ(close_result.return_value_, 0);
  EXPECT_EQ(close_result.errno_, 0);
  // Test `stat`
  struct stat stat_value;
  Api::SysCallIntResult stat_result = os_syscalls.stat(file_path.c_str(), &stat_value);
  EXPECT_EQ(stat_result.return_value_, 0);
  EXPECT_EQ(stat_result.errno_, 0);
  EXPECT_EQ(stat_value.st_size, file_contents.size());
  // Test `unlink`
  Api::SysCallIntResult unlink_result = os_syscalls.unlink(file_path.c_str());
  EXPECT_EQ(unlink_result.return_value_, 0);
  EXPECT_EQ(unlink_result.errno_, 0);
  TestEnvironment::removePath(path);
}

#ifndef WIN32
TEST(OsSyscallsTest, Flock) {
  auto& os_syscalls = Api::OsSysCallsSingleton::get();
  const std::string path{TestEnvironment::temporaryPath("envoy_flock_test")};
  TestEnvironment::createPath(path);
  const Api::SysCallIntResult first = os_syscalls.open(path.c_str(), O_RDONLY);
  const Api::SysCallIntResult second = os_syscalls.open(path.c_str(), O_RDONLY);
  ASSERT_NE(first.return_value_, -1);
  ASSERT_NE(second.return_value_, -1);

  EXPECT_EQ(os_syscalls.flock(first.return_value_, LOCK_EX).return_value_, 0);
  const Api::SysCallIntResult contended =
      os_syscalls.flock(second.return_value_, LOCK_EX | LOCK_NB);
  EXPECT_EQ(contended.return_value_, -1);
  EXPECT_EQ(contended.errno_, EWOULDBLOCK);

  os_syscalls.close(first.return_value_);
  os_syscalls.close(second.return_value_);
  TestEnvironment::removePath(path);
}
#endif

TEST(OsSyscallsTest, SupportsIpTransparent) {
  // Some environments support this and some don't; just call the function to make sure nothing
  // dire (like a crash) happens, without validating the return value.
  Api::OsSysCallsSingleton::get().supportsIpTransparent(TestEnvironment::getIpVersionsForTest()[0]);
}

TEST(OsSyscallsTest, SupportsMptcp) {
  // Some environments support this and some don't; just call the function to make sure nothing
  // dire (like a crash) happens, without validating the return value.
  Api::OsSysCallsSingleton::get().supportsMptcp();
}

TEST(OsSyscallsTest, SupportsReusePortBpfCpuSteering) {
  // Some environments support this and some do not. Just call the function to make sure nothing
  // dire (like a crash) happens, without validating the return value.
  Api::OsSysCallsSingleton::get().supportsReusePortBpfCpuSteering();
}

TEST(OsSyscallsTest, IoCtlInvalidFd) {
  EXPECT_NE(0, Api::OsSysCallsSingleton::get().ioctl(0, 0, nullptr, 0, nullptr, 0, nullptr).errno_);
}

TEST(OsSyscallsTest, RaiseFileLimits) {
  // Not all environments support it, but it is safe to call it.
  Api::OsSysCallsSingleton::get().raiseFileLimits();
}

} // namespace Envoy
