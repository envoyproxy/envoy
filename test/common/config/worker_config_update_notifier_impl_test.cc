#include <string>
#include <vector>

#include "source/common/config/worker_config_update_notifier_impl.h"
#include "source/common/singleton/manager_impl.h"

#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Config {
namespace {

constexpr absl::string_view TypeA = "test.TypeA";
constexpr absl::string_view TypeB = "test.TypeB";

// A source that reports a fixed version as installed once installed_ is set.
class TestSource : public WorkerConfigUpdateNotifierImpl::Source {
public:
  TestSource(absl::string_view type, absl::string_view name) : type_(type), name_(name) {}

  void reportInstalled(const WorkerConfigUpdateNotifier::Callback& callback) const override {
    if (installed_) {
      callback(update());
    }
  }

  WorkerConfigUpdate update() const { return {type_, name_, version_, resource_, 42}; }

  const std::string type_;
  const std::string name_;
  std::string version_{"1"};
  Protobuf::Any resource_;
  bool installed_{false};
};

class WorkerConfigUpdateNotifierImplTest : public testing::Test {
public:
  ::Envoy::Common::CallbackHandlePtr subscribe(absl::string_view type, absl::string_view name) {
    return notifier_->addCallback(type, name, [this](const WorkerConfigUpdate& update) {
      updates_.push_back(absl::StrCat(update.resource_type_, "/", update.resource_name_, "@",
                                      update.version_, "#", update.hash_));
    });
  }

  Singleton::ManagerImpl singleton_manager_;
  WorkerConfigUpdateNotifierImplSharedPtr notifier_{
      WorkerConfigUpdateNotifierImpl::get(singleton_manager_)};
  std::vector<std::string> updates_;
};

// The notifier is a pinned singleton, so it stays alive even if no one holds it.
TEST_F(WorkerConfigUpdateNotifierImplTest, IsPinnedSingleton) {
  WorkerConfigUpdateNotifierImpl* notifier = notifier_.get();
  notifier_.reset();
  EXPECT_EQ(notifier, WorkerConfigUpdateNotifierImpl::get(singleton_manager_).get());
}

// Callbacks are only invoked for the resource type and name that they watch, until their handle is
// destroyed.
TEST_F(WorkerConfigUpdateNotifierImplTest, NotifiesMatchingCallbacks) {
  TestSource a_foo(TypeA, "foo");
  TestSource a_bar(TypeA, "bar");
  TestSource b_foo(TypeB, "foo");
  auto handle = subscribe(TypeA, "foo");

  notifier_->notify(a_bar.update());
  notifier_->notify(b_foo.update());
  EXPECT_TRUE(updates_.empty());

  notifier_->notify(a_foo.update());
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1#42"));

  handle.reset();
  notifier_->notify(a_foo.update());
  EXPECT_EQ(1, updates_.size());
}

// A callback is invoked right away with the matching sources that are installed, and only those.
TEST_F(WorkerConfigUpdateNotifierImplTest, ReportsInstalledSourcesToNewCallbacks) {
  TestSource installed(TypeA, "foo");
  installed.installed_ = true;
  TestSource not_installed(TypeA, "foo");
  TestSource other_type(TypeB, "foo");
  other_type.installed_ = true;
  TestSource other_name(TypeA, "bar");
  other_name.installed_ = true;
  auto installed_handle = notifier_->addSource(TypeA, "foo", installed);
  auto not_installed_handle = notifier_->addSource(TypeA, "foo", not_installed);
  auto other_type_handle = notifier_->addSource(TypeB, "foo", other_type);
  auto other_name_handle = notifier_->addSource(TypeA, "bar", other_name);

  auto handle = subscribe(TypeA, "foo");
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1#42"));
}

// A source is no longer reported once its handle is destroyed.
TEST_F(WorkerConfigUpdateNotifierImplTest, RemovedSourceIsNotReported) {
  TestSource first(TypeA, "foo");
  first.installed_ = true;
  TestSource second(TypeA, "foo");
  second.installed_ = true;
  second.version_ = "2";
  auto first_handle = notifier_->addSource(TypeA, "foo", first);
  auto second_handle = notifier_->addSource(TypeA, "foo", second);

  first_handle.reset();
  auto handle = subscribe(TypeA, "foo");
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@2#42"));
}

// A typed callback watches the resource type of its proto, and is invoked with the installed
// resource unpacked into it, both right away and on later updates.
TEST_F(WorkerConfigUpdateNotifierImplTest, TypedCallback) {
  TestSource installed("google.protobuf.StringValue", "foo");
  installed.installed_ = true;
  Protobuf::StringValue value;
  value.set_value("installed");
  ASSERT_TRUE(installed.resource_.PackFrom(value));
  auto source_handle = notifier_->addSource(installed.type_, installed.name_, installed);

  std::vector<std::string> values;
  auto handle = notifier_->addCallback<Protobuf::StringValue>(
      "foo", [&values](const Protobuf::StringValue& resource, const WorkerConfigUpdate& update) {
        EXPECT_EQ("google.protobuf.StringValue", update.resource_type_);
        values.push_back(resource.value());
      });
  EXPECT_THAT(values, testing::ElementsAre("installed"));

  TestSource updated("google.protobuf.StringValue", "foo");
  value.set_value("updated");
  ASSERT_TRUE(updated.resource_.PackFrom(value));
  notifier_->notify(updated.update());
  // Other resource types aren't unpacked into the proto.
  TestSource other_type("google.protobuf.UInt32Value", "foo");
  notifier_->notify(other_type.update());
  EXPECT_THAT(values, testing::ElementsAre("installed", "updated"));
}

// A resource that doesn't match its resource type is a bug, and isn't passed to typed callbacks.
TEST_F(WorkerConfigUpdateNotifierImplTest, TypedCallbackWithMismatchedResource) {
  auto handle = notifier_->addCallback<Protobuf::StringValue>(
      "foo", [](const Protobuf::StringValue&, const WorkerConfigUpdate&) { FAIL(); });

  TestSource mismatched("google.protobuf.StringValue", "foo");
  Protobuf::UInt32Value value;
  ASSERT_TRUE(mismatched.resource_.PackFrom(value));
  EXPECT_ENVOY_BUG(notifier_->notify(mismatched.update()),
                   "worker config update doesn't match its resource type");
}

} // namespace
} // namespace Config
} // namespace Envoy
