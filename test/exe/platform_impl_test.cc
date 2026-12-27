#ifdef __linux__
#include <sys/prctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#endif

#include "source/exe/platform_impl.h"

#include "test/mocks/common.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {

TEST(PlatformImpl, Basic) {
  PlatformImpl platform;

#ifdef __linux__
  EXPECT_EQ(true, platform.enableCoreDump());
#else
  EXPECT_EQ(false, platform.enableCoreDump());
#endif
}

#ifdef __linux__
// The restriction can't be undone, so it is tested in the child process of a death test. The child
// exits with 0 if everything is as expected.
TEST(PlatformImplDeathTest, DenyExec) {
  EXPECT_EXIT(
      {
        PlatformImpl platform;
        const absl::Status status = platform.denyExec();
        if (absl::IsUnimplemented(status)) {
          // The kernel or the sandbox of the test doesn't support Landlock.
          _exit(0);
        }
        if (!status.ok() || prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) {
          _exit(1);
        }
        // Reading files is not affected.
        FILE* file = fopen("/bin/sh", "r");
        if (file == nullptr) {
          _exit(2);
        }
        fclose(file);
        execl("/bin/sh", "sh", "-c", "exit 4", nullptr);
        _exit(errno == EACCES ? 0 : 3);
      },
      ::testing::ExitedWithCode(0), "");
}
#else
TEST(PlatformImpl, DenyExecIsNotSupported) {
  PlatformImpl platform;
  EXPECT_TRUE(absl::IsUnimplemented(platform.denyExec()));
}
#endif

} // namespace Envoy
