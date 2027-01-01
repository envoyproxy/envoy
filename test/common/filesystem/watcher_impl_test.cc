#ifndef WIN32
#include <unistd.h>
#endif

#include <atomic>
#include <cstdint>
#include <fstream>
#include <thread>

#include "envoy/common/exception.h"

#include "source/common/common/assert.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/filesystem/watcher_impl.h"

#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Filesystem {

using ::Envoy::StatusHelpers::IsOk;
using ::testing::Not;

class WatcherImplTest : public testing::Test {
protected:
  WatcherImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
};

class WatchCallback {
public:
  MOCK_METHOD(void, called, (uint32_t));
};

TEST_F(WatcherImplTest, All) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  unlink(TestEnvironment::temporaryPath("envoy_test/watcher_target").c_str());
  unlink(TestEnvironment::temporaryPath("envoy_test/watcher_link").c_str());
  unlink(TestEnvironment::temporaryPath("envoy_test/watcher_new_target").c_str());
  unlink(TestEnvironment::temporaryPath("envoy_test/watcher_new_link").c_str());

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test"));
  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"));
  }
  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("envoy_test/watcher_target"),
                                 TestEnvironment::temporaryPath("envoy_test/watcher_link"));

  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_new_target"));
  }
  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("envoy_test/watcher_new_target"),
                                 TestEnvironment::temporaryPath("envoy_test/watcher_new_link"));

  WatchCallback callback;
  EXPECT_CALL(callback, called(Watcher::Events::MovedTo)).Times(2);
  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test/watcher_link"),
                              Watcher::Events::MovedTo, [&](uint32_t events) {
                                callback.called(events);
                                dispatcher_->exit();
                                return absl::OkStatus();
                              }));
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("envoy_test/watcher_new_link"),
                              TestEnvironment::temporaryPath("envoy_test/watcher_link"));
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("envoy_test/watcher_new_target"),
                                 TestEnvironment::temporaryPath("envoy_test/watcher_new_link"));
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("envoy_test/watcher_new_link"),
                              TestEnvironment::temporaryPath("envoy_test/watcher_link"));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_F(WatcherImplTest, Create) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  unlink(TestEnvironment::temporaryPath("envoy_test/watcher_target").c_str());
  unlink(TestEnvironment::temporaryPath("envoy_test/watcher_link").c_str());
  unlink(TestEnvironment::temporaryPath("envoy_test/watcher_new_link").c_str());
  unlink(TestEnvironment::temporaryPath("envoy_test/other_file").c_str());

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test"));
  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"));
  }

  WatchCallback callback;
  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test/watcher_link"),
                              Watcher::Events::MovedTo, [&](uint32_t events) {
                                callback.called(events);
                                dispatcher_->exit();
                                return absl::OkStatus();
                              }));

  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/other_file"));
  }
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_CALL(callback, called(Watcher::Events::MovedTo));
  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("envoy_test/watcher_target"),
                                 TestEnvironment::temporaryPath("envoy_test/watcher_new_link"));
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("envoy_test/watcher_new_link"),
                              TestEnvironment::temporaryPath("envoy_test/watcher_link"));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_F(WatcherImplTest, Created) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  const std::string dir = TestEnvironment::temporaryPath("envoy_test/watcher_created");
  TestEnvironment::createPath(dir);

  WatchCallback created_callback;
  // Watchers that don't request Created observe no change for the same event.
  WatchCallback unrequested_callback;
  EXPECT_CALL(unrequested_callback, called(testing::_)).Times(0);
  ASSERT_OK(watcher->addWatch(dir + "/", Watcher::Events::Modified | Watcher::Events::MovedTo,
                              [&](uint32_t events) {
                                unrequested_callback.called(events);
                                return absl::OkStatus();
                              }));
  ASSERT_OK(watcher->addWatch(dir + "/", Watcher::Events::Created, [&](uint32_t events) {
    created_callback.called(events);
    dispatcher_->exit();
    return absl::OkStatus();
  }));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Creating a file without writing it generates only IN_CREATE.
  EXPECT_CALL(created_callback, called(Watcher::Events::Created));
  {
    std::ofstream file(dir + "/new_file");
  }
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_F(WatcherImplTest, Modify) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test"));
  std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"));

  WatchCallback callback;
  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test/watcher_target"),
                              Watcher::Events::Modified, [&](uint32_t events) {
                                callback.called(events);
                                dispatcher_->exit();
                                return absl::OkStatus();
                              }));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  file << "text" << std::flush;
  file.close();
  EXPECT_CALL(callback, called(Watcher::Events::Modified));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_F(WatcherImplTest, BadPath) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  EXPECT_THAT(watcher->addWatch("this_is_not_a_file", Watcher::Events::MovedTo,
                                [&](uint32_t) { return absl::OkStatus(); }),
              Not(IsOk()));

  EXPECT_THAT(watcher->addWatch("this_is_not_a_dir/file", Watcher::Events::MovedTo,
                                [&](uint32_t) { return absl::OkStatus(); }),
              Not(IsOk()));
}

TEST_F(WatcherImplTest, ParentDirectoryRemoved) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test_empty"));

  WatchCallback callback;
  EXPECT_CALL(callback, called(testing::_)).Times(0);

  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test_empty/watcher_link"),
                              Watcher::Events::MovedTo, [&](uint32_t events) {
                                callback.called(events);
                                return absl::OkStatus();
                              }));

  int rc = rmdir(TestEnvironment::temporaryPath("envoy_test_empty").c_str());
  EXPECT_EQ(0, rc);

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

TEST_F(WatcherImplTest, RootDirectoryPath) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

#ifndef WIN32
  EXPECT_OK(
      watcher->addWatch("/", Watcher::Events::MovedTo, [&](uint32_t) { return absl::OkStatus(); }));
#else
  EXPECT_OK(watcher->addWatch("c:\\", Watcher::Events::MovedTo,
                              [&](uint32_t) { return absl::OkStatus(); }));
#endif
}

// Skipping this test on Windows as there is no Windows API able to atomically move a
// directory/symlink when the new name is a non-empty directory
#ifndef WIN32
TEST_F(WatcherImplTest, SymlinkAtomicRename) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test"));
  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test/..timestamp1"));
  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/..timestamp1/watched_file"));
  }

  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("envoy_test/..timestamp1"),
                                 TestEnvironment::temporaryPath("envoy_test/..data"));
  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("envoy_test/..data/watched_file"),
                                 TestEnvironment::temporaryPath("envoy_test/watched_file"));

  WatchCallback callback;
  EXPECT_CALL(callback, called(Watcher::Events::MovedTo));
  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test/"),
                              Watcher::Events::MovedTo, [&](uint32_t events) {
                                callback.called(events);
                                dispatcher_->exit();
                                return absl::OkStatus();
                              }));

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test/..timestamp2"));
  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/..timestamp2/watched_file"));
  }
  TestEnvironment::createSymlink(TestEnvironment::temporaryPath("envoy_test/..timestamp2"),
                                 TestEnvironment::temporaryPath("envoy_test/..tmp"));
  TestEnvironment::renameFile(TestEnvironment::temporaryPath("envoy_test/..tmp"),
                              TestEnvironment::temporaryPath("envoy_test/..data"));

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}
#endif

// Test that callback returning error status is logged and doesn't crash.
TEST_F(WatcherImplTest, CallbackReturnsErrorStatus) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test"));
  std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"));

  WatchCallback callback;
  EXPECT_CALL(callback, called(Watcher::Events::Modified));
  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test/watcher_target"),
                              Watcher::Events::Modified, [&](uint32_t events) {
                                callback.called(events);
                                dispatcher_->exit();
                                // Return an error status - should be logged but not crash.
                                return absl::InternalError("simulated callback error");
                              }));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_LOG_CONTAINS("warn", "Filesystem watch callback for", file << "text" << std::flush;
                      file.close(); dispatcher_->run(Event::Dispatcher::RunType::Block););
}

// Test that callback throwing exception is caught and logged.
TEST_F(WatcherImplTest, CallbackThrowsException) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test"));
  std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"));

  WatchCallback callback;
  EXPECT_CALL(callback, called(Watcher::Events::Modified));
  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test/watcher_target"),
                              Watcher::Events::Modified, [&](uint32_t events) -> absl::Status {
                                callback.called(events);
                                dispatcher_->exit();
                                // Throw an exception - should be caught and logged.
                                throw EnvoyException("simulated callback exception");
                              }));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_LOG_CONTAINS("warn", "threw exception", file << "text" << std::flush; file.close();
                      dispatcher_->run(Event::Dispatcher::RunType::Block););
}

// Test that multiple callbacks can fail without affecting each other.
TEST_F(WatcherImplTest, MultipleCallbacksWithErrors) {
  Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();

  TestEnvironment::createPath(TestEnvironment::temporaryPath("envoy_test"));
  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"));
  }

  int callback_count = 0;
  ASSERT_OK(watcher->addWatch(TestEnvironment::temporaryPath("envoy_test/watcher_target"),
                              Watcher::Events::Modified, [&](uint32_t) {
                                callback_count++;
                                if (callback_count >= 2) {
                                  dispatcher_->exit();
                                }
                                // First callback returns error, second returns OK.
                                if (callback_count == 1) {
                                  return absl::InternalError("first callback error");
                                }
                                return absl::OkStatus();
                              }));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Trigger first modification. The first callback returns error, but watcher continues.
  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"), std::ios::app);
    file << "text1";
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100)); // NO_CHECK_FORMAT(real_time)
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  std::this_thread::sleep_for(std::chrono::milliseconds(100)); // NO_CHECK_FORMAT(real_time)
  // Trigger second modification. It should still work.
  {
    std::ofstream file(TestEnvironment::temporaryPath("envoy_test/watcher_target"), std::ios::app);
    file << "text2";
  }
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(2, callback_count);
}

#ifndef WIN32
// Destroying a watcher must unregister its file event before closing the underlying fd so that
// concurrent fd allocation on another thread cannot reuse the fd while libevent still accesses it.
TEST_F(WatcherImplTest, DestroyConcurrentlyWithFdReuse) {
  std::atomic<bool> done{false};
  Thread::ThreadPtr fd_churn_thread = api_->threadFactory().createThread([&done]() {
    while (!done.load(std::memory_order_relaxed)) {
      int fds[2];
      if (::pipe(fds) == 0) {
        ::close(fds[0]);
        ::close(fds[1]);
      }
    }
  });

  for (int i = 0; i < 500; ++i) {
    Filesystem::WatcherPtr watcher = dispatcher_->createFilesystemWatcher();
    watcher.reset();
  }

  done.store(true, std::memory_order_relaxed);
  fd_churn_thread->join();
}
#endif

} // namespace Filesystem
} // namespace Envoy
