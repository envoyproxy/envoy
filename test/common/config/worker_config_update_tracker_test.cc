#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "source/common/config/worker_config_update_notifier_impl.h"
#include "source/common/config/worker_config_update_tracker.h"
#include "source/common/singleton/manager_impl.h"

#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Config {
namespace {

constexpr absl::string_view Type = "google.protobuf.StringValue";

class WorkerConfigUpdateTrackerTest : public testing::Test {
public:
  WorkerConfigUpdateTrackerTest() { createTracker(); }

  void createTracker() {
    tracker_ = std::make_unique<WorkerConfigUpdateTracker>(
        singleton_manager_, Type, "foo",
        [this]() -> std::optional<WorkerConfigUpdateTracker::Resource> {
          if (!has_resource_) {
            return std::nullopt;
          }
          return WorkerConfigUpdateTracker::Resource{resource_, version_};
        },
        [this]() { ++workers_updated_; });
  }

  // Publishes a new version of the resource, returning the completion callback to invoke once every
  // worker has installed it.
  std::function<void()> publish(absl::string_view version) {
    Protobuf::StringValue value;
    value.set_value(std::string(version));
    EXPECT_TRUE(resource_.PackFrom(value));
    version_ = std::string(version);
    has_resource_ = true;
    tracker_->publish();
    return tracker_->completionCallback();
  }

  // Watches the resource, recording "<type>/<name>@<version>=<value>" for each notified
  // update in updates_.
  WorkerConfigUpdateNotifier::CallbackHandlePtr subscribe() {
    return WorkerConfigUpdateNotifierImpl::get(singleton_manager_)
        ->addCallback<Protobuf::StringValue>(
            "foo", [this](const Protobuf::StringValue& value, const WorkerConfigUpdate& update) {
              updates_.push_back(absl::StrCat(update.resource_type_, "/", update.resource_name_,
                                              "@", update.version_, "=", value.value()));
            });
  }

  // Like subscribe(), also reporting what is already installed.
  WorkerConfigUpdateNotifier::CallbackHandlePtr subscribeAndReport() {
    WorkerConfigUpdateNotifier::CallbackHandlePtr handle = subscribe();
    handle->reportInstalled();
    return handle;
  }

  Singleton::ManagerImpl singleton_manager_;
  Protobuf::Any resource_;
  std::string version_;
  bool has_resource_{false};
  uint64_t workers_updated_{0};
  std::vector<std::string> updates_;
  WorkerConfigUpdateTrackerPtr tracker_;
};

// A published version is notified once every worker has installed it.
TEST_F(WorkerConfigUpdateTrackerTest, NotifiesOnceWorkersAreUpdated) {
  auto handle = subscribe();
  auto complete = publish("1");
  EXPECT_TRUE(updates_.empty());

  complete();
  EXPECT_EQ(1, workers_updated_);
  EXPECT_THAT(updates_, testing::ElementsAre("google.protobuf.StringValue/foo@1=1"));
}

// A version that is superseded before every worker has installed it is counted, but not notified.
TEST_F(WorkerConfigUpdateTrackerTest, SupersededVersionIsNotNotified) {
  auto handle = subscribe();
  auto complete_1 = publish("1");
  auto complete_2 = publish("2");

  complete_1();
  EXPECT_EQ(1, workers_updated_);
  EXPECT_TRUE(updates_.empty());

  complete_2();
  EXPECT_EQ(2, workers_updated_);
  EXPECT_THAT(updates_, testing::ElementsAre("google.protobuf.StringValue/foo@2=2"));
}

// The version that every worker has installed is reported to subscribers that ask for it, and
// only that one.
TEST_F(WorkerConfigUpdateTrackerTest, ReportsInstalledVersion) {
  {
    // Nothing has been published yet.
    auto handle = subscribeAndReport();
    EXPECT_TRUE(updates_.empty());
  }

  auto complete_1 = publish("1");
  {
    // Not yet installed on every worker.
    auto handle = subscribeAndReport();
    EXPECT_TRUE(updates_.empty());
  }

  complete_1();
  {
    auto handle = subscribeAndReport();
    EXPECT_THAT(updates_, testing::ElementsAre("google.protobuf.StringValue/foo@1=1"));
  }

  // A newer version that fails to be installed on the workers, i.e. whose completion never runs,
  // isn't reported, since the workers still have the previous one.
  publish("2");
  auto handle = subscribeAndReport();
  EXPECT_EQ(1, updates_.size());
}

// A completion that runs after the tracker is destroyed does nothing, and the destroyed tracker is
// no longer reported.
TEST_F(WorkerConfigUpdateTrackerTest, TrackerDestroyed) {
  auto complete_1 = publish("1");
  complete_1();
  auto complete_2 = publish("2");
  tracker_.reset();

  complete_2();
  EXPECT_EQ(1, workers_updated_);
  auto handle = subscribeAndReport();
  EXPECT_TRUE(updates_.empty());
}

// A callback must not destroy the tracker while it runs, since the tracker owns the resource that
// the callback is being invoked with, whether it is being notified or reported to.
TEST_F(WorkerConfigUpdateTrackerTest, DestroyingTrackerWhileInvokedIsFatal) {
  auto notifier = WorkerConfigUpdateNotifierImpl::get(singleton_manager_);
  auto destroy_tracker = [this](const WorkerConfigUpdate&) { tracker_.reset(); };
  auto handle = notifier->addCallback(Type, "foo", destroy_tracker);
  auto complete = publish("1");
  EXPECT_DEATH(complete(), "source was destroyed while callbacks were being invoked");

  // Installs the version without the callback, so that it is reported once the callback is added.
  handle.reset();
  complete();
  handle = notifier->addCallback(Type, "foo", destroy_tracker);
  EXPECT_DEATH(handle->reportInstalled(),
               "source was destroyed while callbacks were being invoked");
}

// A version that is installed on every worker but no longer available is a bug.
TEST_F(WorkerConfigUpdateTrackerTest, InstalledVersionNotAvailable) {
  auto handle = subscribe();
  auto complete = publish("1");
  has_resource_ = false;
  EXPECT_ENVOY_BUG(complete(), "google.protobuf.StringValue 'foo' installed on all workers isn't "
                               "available");
}

} // namespace
} // namespace Config
} // namespace Envoy
