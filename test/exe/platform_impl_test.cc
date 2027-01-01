#ifdef __linux__
#include <sys/prctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#endif

#include "source/exe/platform_impl.h"

#include "test/mocks/api/mocks.h"
#include "test/mocks/common.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Return;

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

// Exercises the system calls without a kernel. The strict mocks also verify that nothing is called
// after a failure, and that the file descriptor of the ruleset is closed.
class DenyExecSysCallTest : public testing::Test {
protected:
  void expectCreateRuleset(Api::SysCallIntResult result) {
    EXPECT_CALL(linux_os_sys_calls_, landlock_create_ruleset(testing::NotNull(), 8, 0))
        .WillOnce(Return(result));
  }
  void expectSetNoNewPrivs(Api::SysCallIntResult result) {
    EXPECT_CALL(linux_os_sys_calls_, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
        .WillOnce(Return(result));
  }
  void expectRestrictSelf(Api::SysCallIntResult result) {
    EXPECT_CALL(linux_os_sys_calls_, landlock_restrict_self(RulesetFd, 0)).WillOnce(Return(result));
  }
  void expectCloseRuleset() {
    EXPECT_CALL(os_sys_calls_, close(RulesetFd)).WillOnce(Return(Api::SysCallIntResult{0, 0}));
  }

  static constexpr int RulesetFd = 1234;
  testing::InSequence sequence_;
  PlatformImpl platform_;
  testing::StrictMock<Api::MockLinuxOsSysCalls> linux_os_sys_calls_;
  testing::StrictMock<Api::MockOsSysCalls> os_sys_calls_;
  TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_injector_{&linux_os_sys_calls_};
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector_{&os_sys_calls_};
};

TEST_F(DenyExecSysCallTest, Success) {
  expectCreateRuleset({RulesetFd, 0});
  expectSetNoNewPrivs({0, 0});
  expectRestrictSelf({0, 0});
  expectCloseRuleset();
  EXPECT_TRUE(platform_.denyExec().ok());
}

TEST_F(DenyExecSysCallTest, LandlockIsNotSupported) {
  for (const int error : {ENOSYS, EOPNOTSUPP, EPERM}) {
    expectCreateRuleset({-1, error});
    const absl::Status status = platform_.denyExec();
    EXPECT_TRUE(absl::IsUnimplemented(status));
    EXPECT_THAT(status.message(), testing::HasSubstr("cannot create a Landlock ruleset"));
  }
}

TEST_F(DenyExecSysCallTest, CreateRulesetFails) {
  expectCreateRuleset({-1, EMFILE});
  const absl::Status status = platform_.denyExec();
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_THAT(status.message(), testing::HasSubstr("cannot create a Landlock ruleset"));
}

TEST_F(DenyExecSysCallTest, SetNoNewPrivsFails) {
  expectCreateRuleset({RulesetFd, 0});
  expectSetNoNewPrivs({-1, EINVAL});
  expectCloseRuleset();
  const absl::Status status = platform_.denyExec();
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_THAT(status.message(), testing::HasSubstr("cannot set no_new_privs"));
}

TEST_F(DenyExecSysCallTest, RestrictSelfFails) {
  expectCreateRuleset({RulesetFd, 0});
  expectSetNoNewPrivs({0, 0});
  expectRestrictSelf({-1, E2BIG});
  expectCloseRuleset();
  const absl::Status status = platform_.denyExec();
  EXPECT_TRUE(absl::IsInternal(status));
  EXPECT_THAT(status.message(), testing::HasSubstr("cannot enforce the Landlock ruleset"));
}
#else
TEST(PlatformImpl, DenyExecIsNotSupported) {
  PlatformImpl platform;
  EXPECT_TRUE(absl::IsUnimplemented(platform.denyExec()));
}
#endif

} // namespace Envoy
