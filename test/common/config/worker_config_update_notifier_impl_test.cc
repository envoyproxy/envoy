#include <stdexcept>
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

  WorkerConfigUpdate update() const { return {type_, name_, version_, resource_}; }

  const std::string type_;
  const std::string name_;
  std::string version_{"1"};
  Protobuf::Any resource_;
  bool installed_{false};
};

using CallbackHandlePtr = WorkerConfigUpdateNotifier::CallbackHandlePtr;

class WorkerConfigUpdateNotifierImplTest : public testing::Test {
public:
  CallbackHandlePtr subscribe(absl::string_view type, absl::string_view name) {
    return notifier_->addCallback(type, name, [this](const WorkerConfigUpdate& update) {
      updates_.push_back(
          absl::StrCat(update.resource_type_, "/", update.resource_name_, "@", update.version_));
    });
  }

  // Like subscribe(), also reporting what is already installed.
  CallbackHandlePtr subscribeAndReport(absl::string_view type, absl::string_view name) {
    CallbackHandlePtr handle = subscribe(type, name);
    handle->reportInstalled();
    return handle;
  }

  Singleton::ManagerImpl singleton_manager_;
  WorkerConfigUpdateNotifierImplSharedPtr notifier_{
      WorkerConfigUpdateNotifierImpl::get(singleton_manager_)};
  std::vector<std::string> updates_;
};

// The notifier is a pinned singleton, so it stays alive even if no one holds it.
TEST_F(WorkerConfigUpdateNotifierImplTest, IsPinnedSingleton) {
  std::weak_ptr<WorkerConfigUpdateNotifierImpl> notifier = notifier_;
  notifier_.reset();
  EXPECT_FALSE(notifier.expired());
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
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1"));

  handle.reset();
  notifier_->notify(a_foo.update());
  EXPECT_EQ(1, updates_.size());
}

// Adding a callback doesn't report what is installed. reportInstalled() reports the matching
// sources that are installed, and only those, as often as it is called.
TEST_F(WorkerConfigUpdateNotifierImplTest, ReportsInstalledSources) {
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
  EXPECT_TRUE(updates_.empty());
  handle->reportInstalled();
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1"));
  handle->reportInstalled();
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1", "test.TypeA/foo@1"));
}

// Nothing is reported for a resource that has no sources.
TEST_F(WorkerConfigUpdateNotifierImplTest, ReportsNothingWithoutSources) {
  auto handle = subscribeAndReport(TypeA, "foo");
  EXPECT_TRUE(updates_.empty());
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
  auto handle = subscribeAndReport(TypeA, "foo");
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@2"));
}

// Sources with the same type and name, e.g. RDS subscriptions with different config sources, are
// all reported to the same callbacks.
TEST_F(WorkerConfigUpdateNotifierImplTest, SameNameSourcesFanOut) {
  TestSource first(TypeA, "foo");
  TestSource second(TypeA, "foo");
  first.installed_ = second.installed_ = true;
  second.version_ = "2";
  auto first_source = notifier_->addSource(TypeA, "foo", first);
  auto second_source = notifier_->addSource(TypeA, "foo", second);
  auto callback = subscribe(TypeA, "foo");
  EXPECT_TRUE(updates_.empty());
  callback->reportInstalled();
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1", "test.TypeA/foo@2"));
  notifier_->notify(first.update());
  notifier_->notify(second.update());
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1", "test.TypeA/foo@2",
                                             "test.TypeA/foo@1", "test.TypeA/foo@2"));
}

// A callback may destroy its own handle while it runs. It isn't invoked again, and the other
// callbacks are still invoked, including the ones after it.
TEST_F(WorkerConfigUpdateNotifierImplTest, CallbackCanDestroyItsOwnHandle) {
  TestSource source(TypeA, "foo");
  auto before = subscribe(TypeA, "foo");
  int self_calls = 0;
  CallbackHandlePtr self = notifier_->addCallback(TypeA, "foo", [&](const WorkerConfigUpdate&) {
    ++self_calls;
    self.reset();
  });
  auto after = subscribe(TypeA, "foo");

  notifier_->notify(source.update());
  EXPECT_EQ(1, self_calls);
  EXPECT_EQ(2, updates_.size());
  notifier_->notify(source.update());
  EXPECT_EQ(1, self_calls);
  EXPECT_EQ(4, updates_.size());
}

// A callback may also destroy its own handle while what is installed is reported to it, e.g. a
// one-shot subscriber that has seen what it waited for. The handle is already held then, so this
// works the same as during a notification: the other installed sources aren't reported to it, nor
// are later updates.
TEST_F(WorkerConfigUpdateNotifierImplTest, CallbackCanDestroyItsOwnHandleWhileReported) {
  TestSource first(TypeA, "foo");
  TestSource second(TypeA, "foo");
  first.installed_ = second.installed_ = true;
  second.version_ = "2";
  auto first_source = notifier_->addSource(TypeA, "foo", first);
  auto second_source = notifier_->addSource(TypeA, "foo", second);
  std::vector<std::string> versions;
  CallbackHandlePtr self =
      notifier_->addCallback(TypeA, "foo", [&](const WorkerConfigUpdate& update) {
        versions.push_back(std::string(update.version_));
        self.reset();
      });

  self->reportInstalled();
  EXPECT_EQ(nullptr, self);
  EXPECT_THAT(versions, testing::ElementsAre("1"));
  notifier_->notify(second.update());
  EXPECT_THAT(versions, testing::ElementsAre("1"));
}

// A callback that is the only one watching its resource may also destroy its own handle, after
// which the resource can be watched again.
TEST_F(WorkerConfigUpdateNotifierImplTest, LastCallbackCanDestroyItsOwnHandle) {
  TestSource source(TypeA, "foo");
  CallbackHandlePtr self =
      notifier_->addCallback(TypeA, "foo", [&](const WorkerConfigUpdate&) { self.reset(); });
  notifier_->notify(source.update());
  EXPECT_EQ(nullptr, self);
  notifier_->notify(source.update());

  auto handle = subscribe(TypeA, "foo");
  notifier_->notify(source.update());
  EXPECT_EQ(1, updates_.size());
}

// A callback must not destroy a source while it runs, since the resource that it is being invoked
// with may be owned by the source. There is no safe way to continue.
TEST_F(WorkerConfigUpdateNotifierImplTest, DestroyingSourceWhileInvokedIsFatal) {
  TestSource source(TypeA, "foo");
  source.installed_ = true;
  ::Envoy::Common::CallbackHandlePtr source_handle = notifier_->addSource(TypeA, "foo", source);
  auto handle = notifier_->addCallback(TypeA, "foo",
                                       [&](const WorkerConfigUpdate&) { source_handle.reset(); });

  // While being reported to.
  EXPECT_DEATH(handle->reportInstalled(),
               "source was destroyed while callbacks were being invoked");

  // While being notified.
  EXPECT_DEATH(notifier_->notify(source.update()),
               "source was destroyed while callbacks were being invoked");
}

// Sources of other resources may be destroyed while a callback runs, whether it is being reported
// to or notified, since the callback isn't invoked with their resources.
TEST_F(WorkerConfigUpdateNotifierImplTest, DestroyingOtherSourceWhileInvoked) {
  TestSource foo(TypeA, "foo");
  foo.installed_ = true;
  TestSource bar(TypeA, "bar");
  bar.installed_ = true;
  TestSource b_foo(TypeB, "foo");
  b_foo.installed_ = true;
  auto foo_source = notifier_->addSource(TypeA, "foo", foo);
  auto bar_source = notifier_->addSource(TypeA, "bar", bar);
  auto b_foo_source = notifier_->addSource(TypeB, "foo", b_foo);
  int calls = 0;
  auto handle = notifier_->addCallback(TypeA, "foo", [&](const WorkerConfigUpdate&) {
    ++calls;
    if (calls == 1) {
      bar_source.reset();
    } else {
      b_foo_source.reset();
    }
  });
  handle->reportInstalled();
  EXPECT_EQ(1, calls);
  EXPECT_EQ(nullptr, bar_source);

  notifier_->notify(foo.update());
  EXPECT_EQ(2, calls);
  EXPECT_EQ(nullptr, b_foo_source);

  // The destroyed sources are no longer reported.
  auto bar_handle = subscribeAndReport(TypeA, "bar");
  auto b_foo_handle = subscribeAndReport(TypeB, "foo");
  EXPECT_TRUE(updates_.empty());
}

// A callback that throws ends the invocation, whether it is being reported to or notified, so that
// later reports and notifications are delivered and sources can be destroyed.
TEST_F(WorkerConfigUpdateNotifierImplTest, ThrowingCallback) {
  TestSource source(TypeA, "foo");
  source.installed_ = true;
  auto source_handle = notifier_->addSource(TypeA, "foo", source);
  auto throwing = notifier_->addCallback(
      TypeA, "foo", [](const WorkerConfigUpdate&) { throw std::runtime_error("callback failed"); });

  // While being reported to.
  EXPECT_THROW(throwing->reportInstalled(), std::runtime_error);
  auto handle = subscribeAndReport(TypeA, "foo");
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1"));

  // While being notified. The callbacks after the one that threw aren't invoked.
  updates_.clear();
  EXPECT_THROW(notifier_->notify(source.update()), std::runtime_error);
  EXPECT_TRUE(updates_.empty());

  throwing.reset();
  notifier_->notify(source.update());
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/foo@1"));
  source_handle.reset();
}

// A callback must not add callbacks while it runs, whether it is being reported to or notified. The
// added callback only receives later updates.
TEST_F(WorkerConfigUpdateNotifierImplTest, AddingCallbackWhileInvokedIsABug) {
  TestSource foo(TypeA, "foo");
  foo.installed_ = true;
  TestSource bar(TypeA, "bar");
  auto foo_source = notifier_->addSource(TypeA, "foo", foo);
  std::vector<CallbackHandlePtr> added;
  auto handle = notifier_->addCallback(
      TypeA, "foo", [&](const WorkerConfigUpdate&) { added.push_back(subscribe(TypeA, "bar")); });

  // While being reported to.
  EXPECT_ENVOY_BUG(handle->reportInstalled(),
                   "callback was added while callbacks were being invoked");
#if defined(NDEBUG)
  ASSERT_EQ(1, added.size());
  notifier_->notify(bar.update());
  EXPECT_THAT(updates_, testing::ElementsAre("test.TypeA/bar@1"));
#endif

  // While being notified.
  EXPECT_ENVOY_BUG(notifier_->notify(foo.update()),
                   "callback was added while callbacks were being invoked");
}

// A callback must not report what is installed while it runs, whether to itself or to another
// callback, since that would invoke callbacks while they are being invoked. Nothing is reported.
TEST_F(WorkerConfigUpdateNotifierImplTest, ReportingWhileInvokedIsABug) {
  TestSource source(TypeA, "foo");
  source.installed_ = true;
  auto source_handle = notifier_->addSource(TypeA, "foo", source);
  auto other = subscribe(TypeA, "foo");
  int calls = 0;
  CallbackHandlePtr self;
  self = notifier_->addCallback(TypeA, "foo", [&](const WorkerConfigUpdate&) {
    if (++calls == 1) {
      other->reportInstalled();
      self->reportInstalled();
    }
  });

  // While being reported to.
  EXPECT_ENVOY_BUG(self->reportInstalled(), "reported while callbacks were being invoked");
#if defined(NDEBUG)
  EXPECT_EQ(1, calls);
  EXPECT_TRUE(updates_.empty());
#endif

  // While being notified.
  calls = 0;
  EXPECT_ENVOY_BUG(notifier_->notify(source.update()),
                   "reported while callbacks were being invoked");
}

// A callback must not destroy the handle of another callback while it runs, e.g. the next one,
// which the notification may be about to invoke. The other callback isn't invoked again.
TEST_F(WorkerConfigUpdateNotifierImplTest, DestroyingAnotherHandleWhileInvokedIsABug) {
  TestSource source(TypeA, "foo");
  CallbackHandlePtr next;
  auto first =
      notifier_->addCallback(TypeA, "foo", [&](const WorkerConfigUpdate&) { next.reset(); });
  next = subscribe(TypeA, "foo");
  EXPECT_ENVOY_BUG(notifier_->notify(source.update()),
                   "handle was destroyed while another callback was being invoked");
#if defined(NDEBUG)
  EXPECT_TRUE(updates_.empty());
  notifier_->notify(source.update());
  EXPECT_TRUE(updates_.empty());
#endif
}

// A callback must not cause another notification while it runs. The nested notification is
// dropped.
TEST_F(WorkerConfigUpdateNotifierImplTest, NotifyingWhileInvokedIsABug) {
  TestSource source(TypeA, "foo");
  int calls = 0;
  auto handle = notifier_->addCallback(TypeA, "foo", [&](const WorkerConfigUpdate&) {
    ++calls;
    notifier_->notify(source.update());
  });
  EXPECT_ENVOY_BUG(notifier_->notify(source.update()),
                   "notified while callbacks were being invoked");
#if defined(NDEBUG)
  EXPECT_EQ(1, calls);
#endif
}

// A typed callback watches the resource type of its proto, and is invoked with the installed
// resource unpacked into it, both when it is reported to and on later updates.
TEST_F(WorkerConfigUpdateNotifierImplTest, TypedCallback) {
  TestSource installed("google.protobuf.StringValue", "foo");
  installed.installed_ = true;
  Protobuf::StringValue value;
  value.set_value("installed");
  ASSERT_TRUE(installed.resource_.PackFrom(value));
  auto source_handle = notifier_->addSource(installed.type_, installed.name_, installed);

  std::vector<std::string> values;
  WorkerConfigUpdateNotifier& notifier = *notifier_;
  auto handle = notifier.addCallback<Protobuf::StringValue>(
      "foo", [&values](const Protobuf::StringValue& resource, const WorkerConfigUpdate& update) {
        EXPECT_EQ("google.protobuf.StringValue", update.resource_type_);
        values.push_back(resource.value());
      });
  EXPECT_TRUE(values.empty());
  handle->reportInstalled();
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
