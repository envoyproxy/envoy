#include <memory>
#include <type_traits>

#include "envoy/common/execution_context.h"
#include "envoy/http/filter_factory.h"

#include "source/common/api/api_impl.h"
#include "source/common/common/scope_tracker.h"
#include "source/common/http/conn_manager_impl.h"
#include "source/common/http/filter_manager.h"
#include "source/common/tracing/null_span_impl.h"

#include "test/mocks/common.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

#ifdef ENVOY_ENABLE_EXECUTION_CONTEXT

namespace Envoy {

thread_local const Http::FilterContext* current_filter_context = nullptr;

class TestExecutionContext : public ExecutionContext {
public:
  Envoy::Cleanup onScopeEnter(Envoy::Tracing::Span*) override { return Envoy::Cleanup::noop(); }

  Envoy::Cleanup onScopeEnter(const Http::FilterContext* filter_context) override {
    if (filter_context == nullptr) {
      return Envoy::Cleanup::noop();
    }
    const Http::FilterContext* old_filter_context = current_filter_context;
    current_filter_context = filter_context;
    return {[old_filter_context]() { current_filter_context = old_filter_context; }};
  }

  int activationDepth() const { return activation_depth_; }
  int activationGenerations() const { return activation_generations_; }

private:
  void activate() override {
    if (activation_depth_ == 0) {
      activation_generations_++;
    }
    activation_depth_++;
  }

  void deactivate() override {
    EXPECT_GE(activation_depth_, 0);
    activation_depth_--;
  }

  int activation_depth_ = 0;
  // How many times |activation_depth_| changed from 0 to 1.
  int activation_generations_ = 0;
};

class NonExecutionContextObject : public StreamInfo::FilterState::Object {};

template <typename T>
concept CanSetExecutionContextIndexed =
    requires(StreamInfo::FilterState& fs, std::shared_ptr<T> obj) {
      fs.setIndexedData<StreamInfo::FilterStateIndex::ConnectionExecutionContext>(std::move(obj));
    };

static_assert(std::is_same_v<StreamInfo::IndexedFilterStateType<
                                 StreamInfo::FilterStateIndex::ConnectionExecutionContext>,
                             ExecutionContext>);
static_assert(CanSetExecutionContextIndexed<ExecutionContext>);
static_assert(CanSetExecutionContextIndexed<TestExecutionContext>);
static_assert(!CanSetExecutionContextIndexed<StreamInfo::FilterState::Object>);
static_assert(!CanSetExecutionContextIndexed<NonExecutionContextObject>);

class ExecutionContextTest : public testing::Test {
public:
  static void SetUpTestCase() {
    EXPECT_FALSE(ExecutionContext::isEnabled());
    ExecutionContext::setEnabled(true);
  }

  ExecutionContextTest() {
    ON_CALL(tracked_object_, trackedStream())
        .WillByDefault(testing::Return(OptRef<const StreamInfo::StreamInfo>(stream_info_)));
  }

  void setWithoutContext() {
    context_ = nullptr;
    stream_info_.filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
        StreamInfo::FilterState::LifeSpan::Connection);
  }
  void setWithContext() {
    context_ = std::make_shared<TestExecutionContext>();
    stream_info_.filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
        StreamInfo::FilterState::LifeSpan::Connection);
    stream_info_.filter_state_->setData(kConnectionExecutionContextFilterStateName, context_,
                                        StreamInfo::FilterState::LifeSpan::Connection);
  }
  void setWithIndexedContext() {
    context_ = std::make_shared<TestExecutionContext>();
    stream_info_.filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
        StreamInfo::FilterState::LifeSpan::Connection);
    stream_info_.filter_state_->setIndexedData(
        StreamInfo::FilterStateIndex::ConnectionExecutionContext, context_,
        StreamInfo::FilterState::LifeSpan::Connection);
  }

  testing::NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  testing::NiceMock<MockScopeTrackedObject> tracked_object_;
  std::shared_ptr<TestExecutionContext> context_;
};

TEST_F(ExecutionContextTest, IndexedFilterState) {
  setWithIndexedContext();
  EXPECT_TRUE(stream_info_.filter_state_->hasIndexedData(
      StreamInfo::FilterStateIndex::ConnectionExecutionContext));
  EXPECT_EQ(ExecutionContext::fromStreamInfo(OptRef<const StreamInfo::StreamInfo>(stream_info_)),
            context_.get());
}

TEST_F(ExecutionContextTest, TypedIndexedFilterState) {
  EXPECT_EQ(kConnectionExecutionContextFilterStateName,
            StreamInfo::FilterState::indexToName(
                StreamInfo::FilterStateIndex::ConnectionExecutionContext));
  EXPECT_EQ(StreamInfo::FilterStateIndex::ConnectionExecutionContext,
            StreamInfo::FilterState::nameToIndex(kConnectionExecutionContextFilterStateName));

  context_ = std::make_shared<TestExecutionContext>();
  stream_info_.filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  stream_info_.filter_state_
      ->setIndexedData<StreamInfo::FilterStateIndex::ConnectionExecutionContext>(
          context_, StreamInfo::FilterState::LifeSpan::Connection);

  EXPECT_TRUE(stream_info_.filter_state_->hasIndexedData(
      StreamInfo::FilterStateIndex::ConnectionExecutionContext));
  bool is_canonical = false;
  const auto* canonical_object = stream_info_.filter_state_->getIndexedDataReadOnlyCanonical(
      StreamInfo::FilterStateIndex::ConnectionExecutionContext, is_canonical);
  EXPECT_EQ(context_.get(), canonical_object);
  EXPECT_TRUE(is_canonical);
  EXPECT_EQ(ExecutionContext::fromStreamInfo(OptRef<const StreamInfo::StreamInfo>(stream_info_)),
            context_.get());

  // Verify legacy runtime-indexed getters remain source-compatible for downstream callers.
  EXPECT_EQ(context_.get(), stream_info_.filter_state_->getIndexedDataReadOnly<ExecutionContext>(
                                StreamInfo::FilterStateIndex::ConnectionExecutionContext));
  EXPECT_EQ(context_.get(), stream_info_.filter_state_->getIndexedDataMutable<ExecutionContext>(
                                StreamInfo::FilterStateIndex::ConnectionExecutionContext));
}

TEST_F(ExecutionContextTest, MismatchedFilterStateObjectIgnored) {
  stream_info_.filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  stream_info_.filter_state_->setData(kConnectionExecutionContextFilterStateName,
                                      std::make_shared<NonExecutionContextObject>(),
                                      StreamInfo::FilterState::LifeSpan::Connection);

  EXPECT_TRUE(stream_info_.filter_state_->hasIndexedData(
      StreamInfo::FilterStateIndex::ConnectionExecutionContext));
  EXPECT_EQ(nullptr,
            ExecutionContext::fromStreamInfo(OptRef<const StreamInfo::StreamInfo>(stream_info_)));
  ScopedExecutionContext scoped_context(&tracked_object_);
  EXPECT_TRUE(scoped_context.isNull());
}

TEST_F(ExecutionContextTest, DualObjectBaseCanonicalization) {
  class DualObjectPrefix : public StreamInfo::FilterState::Object {
  public:
    explicit DualObjectPrefix(int value) : value_(value) {}
    int value() const { return value_; }

  private:
    int value_;
  };

  class DualObjectExecutionContext : public DualObjectPrefix, public TestExecutionContext {
  public:
    explicit DualObjectExecutionContext(int value) : DualObjectPrefix(value) {}
  };

  auto dual = std::make_shared<DualObjectExecutionContext>(7);
  std::shared_ptr<StreamInfo::FilterState::Object> via_other_base(
      dual, static_cast<DualObjectPrefix*>(dual.get()));
  ASSERT_NE(via_other_base.get(), static_cast<const StreamInfo::FilterState::Object*>(
                                      static_cast<const ExecutionContext*>(dual.get())));

  stream_info_.filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  stream_info_.filter_state_->setData(kConnectionExecutionContextFilterStateName, via_other_base,
                                      StreamInfo::FilterState::LifeSpan::Connection);

  // By-name write leaves the slot unmarked so typed lookup safely falls back to dynamic_cast.
  bool is_canonical = true;
  EXPECT_NE(nullptr, stream_info_.filter_state_->getIndexedDataReadOnlyCanonical(
                         StreamInfo::FilterStateIndex::ConnectionExecutionContext, is_canonical));
  EXPECT_FALSE(is_canonical);
  EXPECT_EQ(static_cast<ExecutionContext*>(dual.get()),
            ExecutionContext::fromStreamInfo(OptRef<const StreamInfo::StreamInfo>(stream_info_)));
  EXPECT_EQ(7, stream_info_.filter_state_
                   ->getDataReadOnly<DualObjectPrefix>(kConnectionExecutionContextFilterStateName)
                   ->value());

  {
    ScopedExecutionContext scoped_context(&tracked_object_);
    EXPECT_FALSE(scoped_context.isNull());
    EXPECT_EQ(1, dual->activationDepth());
    EXPECT_EQ(1, dual->activationGenerations());
  }
  EXPECT_EQ(0, dual->activationDepth());

  // Compile-time setIndexedData converts to ExecutionContext's own Object base and marks canonical.
  stream_info_.filter_state_
      ->setIndexedData<StreamInfo::FilterStateIndex::ConnectionExecutionContext>(
          dual, StreamInfo::FilterState::LifeSpan::Connection);
  is_canonical = false;
  EXPECT_NE(nullptr, stream_info_.filter_state_->getIndexedDataReadOnlyCanonical(
                         StreamInfo::FilterStateIndex::ConnectionExecutionContext, is_canonical));
  EXPECT_TRUE(is_canonical);
  EXPECT_EQ(static_cast<ExecutionContext*>(dual.get()),
            ExecutionContext::fromStreamInfo(OptRef<const StreamInfo::StreamInfo>(stream_info_)));
}

TEST_F(ExecutionContextTest, NullContext) {
  {
    ScopedExecutionContext scoped_context(nullptr);
    EXPECT_TRUE(scoped_context.isNull());
  }
  {
    ScopedExecutionContext scoped_context;
    EXPECT_TRUE(scoped_context.isNull());
  }
  {
    setWithoutContext();
    ScopedExecutionContext scoped_context(&tracked_object_);
    EXPECT_TRUE(scoped_context.isNull());
  }
}

TEST_F(ExecutionContextTest, NestedScopes) {
  setWithContext();

  EXPECT_EQ(context_->activationDepth(), 0);
  EXPECT_EQ(context_->activationGenerations(), 0);

  {
    ScopedExecutionContext scoped_context(&tracked_object_);
    EXPECT_EQ(context_->activationDepth(), 1);
    EXPECT_EQ(context_->activationGenerations(), 1);
    {
      ScopedExecutionContext nested_scoped_context(&tracked_object_);
      EXPECT_EQ(context_->activationDepth(), 2);
      EXPECT_EQ(context_->activationGenerations(), 1);
    }
    EXPECT_EQ(context_->activationDepth(), 1);
    EXPECT_EQ(context_->activationGenerations(), 1);
  }
  EXPECT_EQ(context_->activationDepth(), 0);
  EXPECT_EQ(context_->activationGenerations(), 1);
}

TEST_F(ExecutionContextTest, DisjointScopes) {
  setWithContext();

  for (int i = 1; i < 5; i++) {
    ScopedExecutionContext scoped_context(&tracked_object_);
    EXPECT_EQ(context_->activationDepth(), 1);
    EXPECT_EQ(context_->activationGenerations(), i);
  }

  EXPECT_EQ(context_->activationDepth(), 0);
}

TEST_F(ExecutionContextTest, InScopeTrackerScopeState) {
  Api::ApiPtr api(Api::createApiForTest());
  Event::DispatcherPtr dispatcher(api->allocateDispatcher("test_thread"));
  EXPECT_CALL(tracked_object_, trackedStream())
      .Times(2)
      .WillRepeatedly(testing::Return(OptRef<const StreamInfo::StreamInfo>(stream_info_)));

  setWithContext();
  EXPECT_EQ(context_->activationDepth(), 0);
  EXPECT_EQ(context_->activationGenerations(), 0);
  {
    ScopeTrackerScopeState scope(&tracked_object_, *dispatcher);
    EXPECT_EQ(context_->activationDepth(), 1);
    EXPECT_EQ(context_->activationGenerations(), 1);
  }

  EXPECT_EQ(context_->activationDepth(), 0);
  EXPECT_EQ(context_->activationGenerations(), 1);

  setWithoutContext();
  {
    ScopeTrackerScopeState scope(&tracked_object_, *dispatcher);
  }
}

TEST_F(ExecutionContextTest, NoopScope) {
  OptRef<const StreamInfo::StreamInfo> null_stream_info;
  Http::FilterContext* null_filter_context = nullptr;
  Tracing::Span* null_tracing_span = nullptr;
  ENVOY_EXECUTION_SCOPE(null_stream_info, null_filter_context);
  ENVOY_EXECUTION_SCOPE(null_stream_info, null_tracing_span);

  Http::FilterContext filter_context;
  ENVOY_EXECUTION_SCOPE(null_stream_info, &filter_context);
  ENVOY_EXECUTION_SCOPE(null_stream_info, &Tracing::NullSpan::instance());

  setWithContext();
  EXPECT_CALL(tracked_object_, trackedStream())
      .Times(2)
      .WillRepeatedly(testing::Return(OptRef<const StreamInfo::StreamInfo>(stream_info_)));
  ENVOY_EXECUTION_SCOPE(tracked_object_.trackedStream(), null_filter_context);
  ENVOY_EXECUTION_SCOPE(tracked_object_.trackedStream(), null_tracing_span);
}

TEST_F(ExecutionContextTest, FilterScope) {
  setWithContext();
  EXPECT_CALL(tracked_object_, trackedStream())
      .Times(2)
      .WillRepeatedly(testing::Return(OptRef<const StreamInfo::StreamInfo>(stream_info_)));

  Http::FilterContext outer_filter_context{"outer_filter"};
  ENVOY_EXECUTION_SCOPE(tracked_object_.trackedStream(), &outer_filter_context);
  EXPECT_EQ(current_filter_context, &outer_filter_context);

  {
    Http::FilterContext inner_filter_context{"inner_filter"};
    ENVOY_EXECUTION_SCOPE(tracked_object_.trackedStream(), &inner_filter_context);
    EXPECT_EQ(current_filter_context, &inner_filter_context);
  }

  EXPECT_EQ(current_filter_context, &outer_filter_context);
}

// Make sure source/common/http/conn_manager_impl.cc compiles with ENVOY_ENABLE_EXECUTION_CONTEXT.
TEST_F(ExecutionContextTest, ConnectionManagerImplCompiles) {
  const Http::ConnectionManagerImpl* impl = nullptr;
  EXPECT_EQ(impl, impl);
}

// Make sure source/common/http/filter_manager.cc compiles with ENVOY_ENABLE_EXECUTION_CONTEXT.
TEST_F(ExecutionContextTest, FilterManagerCompiles) {
  const Http::FilterManager* manager = nullptr;
  EXPECT_EQ(manager, manager);
}

} // namespace Envoy

#else

namespace Envoy {

TEST(ExecutionContextDisabledTest, FeatureIsDisabled) {
  // Confirm that the test suite runs and succeeds when execution context is disabled.
  SUCCEED();
}

} // namespace Envoy

#endif
