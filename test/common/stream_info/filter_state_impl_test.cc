#include <functional>
#include <memory>
#include <string>
#include <type_traits>

#include "envoy/common/exception.h"

#include "source/common/http/filter_manager.h"
#include "source/common/network/downstream_network_namespace.h"
#include "source/common/network/upstream_server_name.h"
#include "source/common/network/upstream_socket_options_filter_state.h"
#include "source/common/network/upstream_subject_alt_names.h"
#include "source/common/router/config_impl.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace StreamInfo {
namespace {

class TestStoredTypeTracking : public FilterState::Object {
public:
  TestStoredTypeTracking(int value, size_t* access_count, size_t* destruction_count)
      : value_(value), access_count_(access_count), destruction_count_(destruction_count) {}
  ~TestStoredTypeTracking() override {
    if (destruction_count_) {
      ++*destruction_count_;
    }
  }

  int access() const {
    if (access_count_) {
      ++*access_count_;
    }
    return value_;
  }

private:
  int value_;
  size_t* access_count_;
  size_t* destruction_count_;
};

class SimpleType : public FilterState::Object {
public:
  SimpleType(int value) : value_(value) {}

  int access() const { return value_; }
  void set(int value) { value_ = value; }

private:
  int value_;
};

class FilterStateImplTest : public testing::Test {
public:
  FilterStateImplTest() {
    resetFilterState();
    Assert::resetEnvoyBugCountersForTest();
  }

  void resetFilterState() {
    filter_state_ = std::make_unique<FilterStateImpl>(FilterState::LifeSpan::FilterChain);
  }
  FilterState& filterState() { return *filter_state_; }

private:
  std::unique_ptr<FilterStateImpl> filter_state_;
};

class A : public FilterState::Object {};
class B : public A {};
class C : public B {};

template <FilterStateIndex Index, typename T>
concept CanSetIndexedData =
    requires(FilterState& fs, std::shared_ptr<T> obj) { fs.setIndexedData<Index>(std::move(obj)); };

// Verify exact canonical type bindings for all default-enabled FilterStateIndex values.
static_assert(std::is_same_v<IndexedFilterStateType<FilterStateIndex::LocalReplyOwner>,
                             Http::LocalReplyOwnerObject>);
static_assert(std::is_same_v<IndexedFilterStateType<FilterStateIndex::UpstreamServerName>,
                             Network::UpstreamServerName>);
static_assert(std::is_same_v<IndexedFilterStateType<FilterStateIndex::UpstreamSocketOptions>,
                             Network::UpstreamSocketOptionsFilterState>);
static_assert(std::is_same_v<IndexedFilterStateType<FilterStateIndex::UpstreamSubjectAltNames>,
                             Network::UpstreamSubjectAltNames>);
static_assert(std::is_same_v<IndexedFilterStateType<FilterStateIndex::NetworkNamespace>,
                             Network::DownstreamNetworkNamespace>);
static_assert(std::is_same_v<IndexedFilterStateType<FilterStateIndex::OriginalConnectPort>,
                             Router::OriginalConnectPort>);

// Verify setIndexedData<Index> accepts only the canonical type (or subclasses) and rejects
// FilterState::Object or unrelated subtypes at compile time.
static_assert(CanSetIndexedData<FilterStateIndex::LocalReplyOwner, Http::LocalReplyOwnerObject>);
static_assert(!CanSetIndexedData<FilterStateIndex::LocalReplyOwner, FilterState::Object>);
static_assert(!CanSetIndexedData<FilterStateIndex::LocalReplyOwner, SimpleType>);
static_assert(!CanSetIndexedData<FilterStateIndex::LocalReplyOwner, Network::UpstreamServerName>);

static_assert(CanSetIndexedData<FilterStateIndex::UpstreamServerName, Network::UpstreamServerName>);
static_assert(!CanSetIndexedData<FilterStateIndex::UpstreamServerName, FilterState::Object>);
static_assert(!CanSetIndexedData<FilterStateIndex::UpstreamServerName, SimpleType>);
static_assert(
    !CanSetIndexedData<FilterStateIndex::UpstreamServerName, Network::UpstreamSubjectAltNames>);

static_assert(CanSetIndexedData<FilterStateIndex::UpstreamSocketOptions,
                                Network::UpstreamSocketOptionsFilterState>);
static_assert(!CanSetIndexedData<FilterStateIndex::UpstreamSocketOptions, FilterState::Object>);
static_assert(!CanSetIndexedData<FilterStateIndex::UpstreamSocketOptions, SimpleType>);

static_assert(
    CanSetIndexedData<FilterStateIndex::UpstreamSubjectAltNames, Network::UpstreamSubjectAltNames>);
static_assert(!CanSetIndexedData<FilterStateIndex::UpstreamSubjectAltNames, FilterState::Object>);
static_assert(!CanSetIndexedData<FilterStateIndex::UpstreamSubjectAltNames, SimpleType>);

static_assert(
    CanSetIndexedData<FilterStateIndex::NetworkNamespace, Network::DownstreamNetworkNamespace>);
static_assert(!CanSetIndexedData<FilterStateIndex::NetworkNamespace, FilterState::Object>);
static_assert(!CanSetIndexedData<FilterStateIndex::NetworkNamespace, SimpleType>);

static_assert(
    CanSetIndexedData<FilterStateIndex::OriginalConnectPort, Router::OriginalConnectPort>);
static_assert(!CanSetIndexedData<FilterStateIndex::OriginalConnectPort, FilterState::Object>);
static_assert(!CanSetIndexedData<FilterStateIndex::OriginalConnectPort, SimpleType>);

template <FilterStateIndex Index> void expectMismatchedStringWriteUnmarked(FilterState& state) {
  const std::string name = std::string(FilterState::indexToName(Index));
  state.setData(name, std::make_shared<SimpleType>(91), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(state.hasIndexedData(Index));
  EXPECT_EQ(nullptr, state.getIndexedDataReadOnly<Index>());
  EXPECT_EQ(nullptr, state.getIndexedDataMutable<Index>());
  ASSERT_NE(nullptr, state.getDataReadOnly<SimpleType>(name));
  EXPECT_EQ(91, state.getDataReadOnly<SimpleType>(name)->access());
}

bool isCanonicalReadOnly(const FilterState& state, FilterStateIndex index) {
  bool is_canonical = false;
  state.getIndexedDataReadOnlyCanonical(index, is_canonical);
  return is_canonical;
}

bool isCanonicalMutable(FilterState& state, FilterStateIndex index) {
  bool is_canonical = false;
  state.getIndexedDataMutableCanonical(index, is_canonical);
  return is_canonical;
}

} // namespace

TEST_F(FilterStateImplTest, Simple) {
  size_t access_count = 0u;
  size_t destruction_count = 0u;
  filterState().setData(
      "test_name", std::make_unique<TestStoredTypeTracking>(5, &access_count, &destruction_count),
      FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(0u, access_count);
  EXPECT_EQ(0u, destruction_count);

  EXPECT_EQ(5, filterState().getDataReadOnly<TestStoredTypeTracking>("test_name")->access());
  EXPECT_EQ(1u, access_count);
  EXPECT_EQ(0u, destruction_count);

  resetFilterState();
  EXPECT_EQ(1u, access_count);
  EXPECT_EQ(1u, destruction_count);
}

TEST_F(FilterStateImplTest, SharedPointerAccessor) {
  size_t access_count = 0u;
  size_t destruction_count = 0u;
  filterState().setData(
      "test_name", std::make_shared<TestStoredTypeTracking>(5, &access_count, &destruction_count),
      FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(0u, access_count);
  EXPECT_EQ(0u, destruction_count);

  {
    auto obj = filterState().getDataSharedMutableGeneric("test_name");
    EXPECT_EQ(5, dynamic_cast<TestStoredTypeTracking*>(obj.get())->access());
    EXPECT_EQ(1u, access_count);
    EXPECT_EQ(0u, destruction_count);

    resetFilterState();
    EXPECT_EQ(1u, access_count);
    EXPECT_EQ(0u, destruction_count);
  }

  EXPECT_EQ(1u, destruction_count);
}

TEST_F(FilterStateImplTest, SameTypes) {
  size_t access_count_1 = 0u;
  size_t access_count_2 = 0u;
  size_t destruction_count = 0u;
  static const int ValueOne = 5;
  static const int ValueTwo = 6;

  filterState().setData(
      "test_1",
      std::make_unique<TestStoredTypeTracking>(ValueOne, &access_count_1, &destruction_count),
      FilterState::LifeSpan::FilterChain);
  filterState().setData(
      "test_2",
      std::make_unique<TestStoredTypeTracking>(ValueTwo, &access_count_2, &destruction_count),
      FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(0u, access_count_1);
  EXPECT_EQ(0u, access_count_2);
  EXPECT_EQ(0u, destruction_count);

  EXPECT_EQ(ValueOne, filterState().getDataReadOnly<TestStoredTypeTracking>("test_1")->access());
  EXPECT_EQ(1u, access_count_1);
  EXPECT_EQ(0u, access_count_2);
  EXPECT_EQ(ValueTwo, filterState().getDataReadOnly<TestStoredTypeTracking>("test_2")->access());
  EXPECT_EQ(1u, access_count_1);
  EXPECT_EQ(1u, access_count_2);
  resetFilterState();
  EXPECT_EQ(2u, destruction_count);
}

TEST_F(FilterStateImplTest, SimpleTypeReadOnly) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_2", std::make_unique<SimpleType>(2),
                        FilterState::LifeSpan::FilterChain);

  EXPECT_EQ(1, filterState().getDataReadOnly<SimpleType>("test_1")->access());
  EXPECT_EQ(2, filterState().getDataReadOnly<SimpleType>("test_2")->access());
}

TEST_F(FilterStateImplTest, SimpleTypeMutable) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_2", std::make_unique<SimpleType>(2),
                        FilterState::LifeSpan::FilterChain);

  EXPECT_EQ(1, filterState().getDataReadOnly<SimpleType>("test_1")->access());
  EXPECT_EQ(2, filterState().getDataReadOnly<SimpleType>("test_2")->access());

  filterState().getDataMutable<SimpleType>("test_1")->set(100);
  filterState().getDataMutable<SimpleType>("test_2")->set(200);
  EXPECT_EQ(100, filterState().getDataReadOnly<SimpleType>("test_1")->access());
  EXPECT_EQ(200, filterState().getDataReadOnly<SimpleType>("test_2")->access());
}

TEST_F(FilterStateImplTest, NoNameConflictMutableAndMutable) {
  // Mutable data can be overwritten by another mutable data of same or different type.

  // mutable + mutable - same type
  filterState().setData("test_2", std::make_unique<SimpleType>(3),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_2", std::make_unique<SimpleType>(4),
                        FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(4, filterState().getDataMutable<SimpleType>("test_2")->access());

  // mutable + mutable - different types
  filterState().setData("test_4", std::make_unique<SimpleType>(7),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_4", std::make_unique<TestStoredTypeTracking>(8, nullptr, nullptr),
                        FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(8, filterState().getDataReadOnly<TestStoredTypeTracking>("test_4")->access());
}

TEST_F(FilterStateImplTest, UnknownName) {
  EXPECT_EQ(nullptr, filterState().getDataReadOnly<SimpleType>("test_1"));
  EXPECT_EQ(nullptr, filterState().getDataMutable<SimpleType>("test_1"));
  EXPECT_EQ(nullptr, filterState().getDataSharedMutableGeneric("test_1"));
}

TEST_F(FilterStateImplTest, WrongTypeGet) {
  filterState().setData("test_name", std::make_unique<TestStoredTypeTracking>(5, nullptr, nullptr),
                        FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(5, filterState().getDataReadOnly<TestStoredTypeTracking>("test_name")->access());
  EXPECT_EQ(nullptr, filterState().getDataReadOnly<SimpleType>("test_name"));
}

TEST_F(FilterStateImplTest, FungibleInheritance) {
  filterState().setData("testB", std::make_unique<B>(), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasData<B>("testB"));
  EXPECT_TRUE(filterState().hasData<A>("testB"));
  EXPECT_FALSE(filterState().hasData<C>("testB"));

  filterState().setData("testC", std::make_unique<C>(), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasData<B>("testC"));
  EXPECT_TRUE(filterState().hasData<A>("testC"));
  EXPECT_TRUE(filterState().hasData<C>("testC"));
}

TEST_F(FilterStateImplTest, HasData) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasData<SimpleType>("test_1"));
  EXPECT_FALSE(filterState().hasData<SimpleType>("test_2"));
  EXPECT_FALSE(filterState().hasData<TestStoredTypeTracking>("test_1"));
  EXPECT_FALSE(filterState().hasData<TestStoredTypeTracking>("test_2"));
  EXPECT_TRUE(filterState().hasDataWithName("test_1"));
  EXPECT_FALSE(filterState().hasDataWithName("test_2"));
}

TEST_F(FilterStateImplTest, LifeSpanInitFromParent) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_2", std::make_unique<SimpleType>(2),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_3", std::make_unique<SimpleType>(3), FilterState::LifeSpan::Request);
  filterState().setData("test_4", std::make_unique<SimpleType>(4), FilterState::LifeSpan::Request);
  filterState().setData("test_5", std::make_unique<SimpleType>(5),
                        FilterState::LifeSpan::Connection);
  filterState().setData("test_6", std::make_unique<SimpleType>(6),
                        FilterState::LifeSpan::Connection);

  FilterStateImpl new_filter_state(filterState().parent(), FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_1"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_2"));
  EXPECT_TRUE(new_filter_state.hasDataWithName("test_3"));
  EXPECT_TRUE(new_filter_state.hasDataWithName("test_4"));
  EXPECT_TRUE(new_filter_state.hasDataWithName("test_5"));
  EXPECT_TRUE(new_filter_state.hasDataWithName("test_6"));
  EXPECT_EQ(3, new_filter_state.getDataMutable<SimpleType>("test_3")->access());
  EXPECT_EQ(4, new_filter_state.getDataMutable<SimpleType>("test_4")->access());
  EXPECT_EQ(5, new_filter_state.getDataMutable<SimpleType>("test_5")->access());
  EXPECT_EQ(6, new_filter_state.getDataMutable<SimpleType>("test_6")->access());
}

TEST_F(FilterStateImplTest, LifeSpanInitFromGrandparent) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_2", std::make_unique<SimpleType>(2),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_3", std::make_unique<SimpleType>(3), FilterState::LifeSpan::Request);
  filterState().setData("test_4", std::make_unique<SimpleType>(4), FilterState::LifeSpan::Request);
  filterState().setData("test_5", std::make_unique<SimpleType>(5),
                        FilterState::LifeSpan::Connection);
  filterState().setData("test_6", std::make_unique<SimpleType>(6),
                        FilterState::LifeSpan::Connection);

  FilterStateImpl new_filter_state(filterState().parent()->parent(),
                                   FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_1"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_2"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_3"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_4"));
  EXPECT_TRUE(new_filter_state.hasDataWithName("test_5"));
  EXPECT_TRUE(new_filter_state.hasDataWithName("test_6"));
  EXPECT_EQ(5, new_filter_state.getDataMutable<SimpleType>("test_5")->access());
  EXPECT_EQ(6, new_filter_state.getDataMutable<SimpleType>("test_6")->access());
}

TEST_F(FilterStateImplTest, LifeSpanInitFromNonParent) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_2", std::make_unique<SimpleType>(2),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_3", std::make_unique<SimpleType>(3), FilterState::LifeSpan::Request);
  filterState().setData("test_4", std::make_unique<SimpleType>(4), FilterState::LifeSpan::Request);
  filterState().setData("test_5", std::make_unique<SimpleType>(5),
                        FilterState::LifeSpan::Connection);
  filterState().setData("test_6", std::make_unique<SimpleType>(6),
                        FilterState::LifeSpan::Connection);

  FilterStateImpl new_filter_state(filterState().parent(), FilterState::LifeSpan::Request);
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_1"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_2"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_3"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_4"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_5"));
  EXPECT_FALSE(new_filter_state.hasDataWithName("test_6"));
}

TEST_F(FilterStateImplTest, SharedWithUpstream) {
  auto shared = std::make_shared<SimpleType>(1);
  filterState().setData("shared_1", shared, FilterState::LifeSpan::FilterChain,
                        StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  filterState().setData("test_2", std::make_shared<SimpleType>(2),
                        FilterState::LifeSpan::FilterChain);
  filterState().setData("test_3", std::make_shared<SimpleType>(3), FilterState::LifeSpan::Request);
  filterState().setData("shared_4", std::make_shared<SimpleType>(4), FilterState::LifeSpan::Request,
                        StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  filterState().setData("shared_5", std::make_shared<SimpleType>(5),
                        FilterState::LifeSpan::Connection,
                        StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  filterState().setData("test_6", std::make_shared<SimpleType>(6),
                        FilterState::LifeSpan::Connection);
  filterState().setData("shared_7", std::make_shared<SimpleType>(7),
                        FilterState::LifeSpan::Connection,
                        StreamSharingMayImpactPooling::SharedWithUpstreamConnectionOnce);
  auto objects = filterState().objectsSharedWithUpstreamConnection();
  EXPECT_EQ(objects->size(), 4);
  std::sort(objects->begin(), objects->end(),
            [](const auto& lhs, const auto& rhs) -> bool { return lhs.name_ < rhs.name_; });
  EXPECT_EQ(objects->at(0).name_, "shared_1");
  EXPECT_EQ(objects->at(0).stream_sharing_,
            StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  EXPECT_EQ(objects->at(0).data_.get(), shared.get());
  EXPECT_EQ(objects->at(1).name_, "shared_4");
  EXPECT_EQ(objects->at(1).stream_sharing_,
            StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  EXPECT_EQ(objects->at(2).name_, "shared_5");
  EXPECT_EQ(objects->at(2).stream_sharing_,
            StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  EXPECT_EQ(objects->at(3).name_, "shared_7");
  EXPECT_EQ(objects->at(3).stream_sharing_, StreamSharingMayImpactPooling::None);
}

TEST_F(FilterStateImplTest, HasDataAtOrAboveLifeSpan) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  EXPECT_FALSE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Request));
  EXPECT_FALSE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));

  filterState().setData("test_2", std::make_unique<SimpleType>(2), FilterState::LifeSpan::Request);
  EXPECT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  EXPECT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Request));
  EXPECT_FALSE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));

  filterState().setData("test_3", std::make_unique<SimpleType>(3),
                        FilterState::LifeSpan::Connection);
  EXPECT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  EXPECT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Request));
  EXPECT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
}

TEST_F(FilterStateImplTest, SetSameDataWithDifferentLifeSpan) {
  filterState().setData("test_1", std::make_unique<SimpleType>(1),
                        FilterState::LifeSpan::Connection);
  // Test reset on smaller LifeSpan
  EXPECT_ENVOY_BUG(filterState().setData("test_1", std::make_unique<SimpleType>(2),
                                         FilterState::LifeSpan::FilterChain),
                   "FilterStateAccessViolation: FilterState::setData<T> called twice with "
                   "conflicting life_span on the same data_name: test_1.");
  Assert::resetEnvoyBugCountersForTest();
  EXPECT_ENVOY_BUG(filterState().setData("test_1", std::make_unique<SimpleType>(2),
                                         FilterState::LifeSpan::Request),
                   "FilterStateAccessViolation: FilterState::setData<T> called twice with "
                   "conflicting life_span on the same data_name: test_1.");

  // Still mutable on the correct LifeSpan.
  filterState().setData("test_1", std::make_unique<SimpleType>(2),
                        FilterState::LifeSpan::Connection);
  EXPECT_EQ(2, filterState().getDataMutable<SimpleType>("test_1")->access());

  filterState().setData("test_2", std::make_unique<SimpleType>(1), FilterState::LifeSpan::Request);
  // Test reset on smaller and greater LifeSpan
  EXPECT_ENVOY_BUG(filterState().setData("test_2", std::make_unique<SimpleType>(2),
                                         FilterState::LifeSpan::FilterChain),
                   "FilterStateAccessViolation: FilterState::setData<T> called twice with "
                   "conflicting life_span on the same data_name: test_2.");
  Assert::resetEnvoyBugCountersForTest();
  EXPECT_ENVOY_BUG(filterState().setData("test_2", std::make_unique<SimpleType>(2),
                                         FilterState::LifeSpan::Connection),
                   "FilterStateAccessViolation: FilterState::setData<T> called twice with "
                   "conflicting life_span on the same data_name: test_2.");

  // Still mutable on the correct LifeSpan.
  filterState().setData("test_2", std::make_unique<SimpleType>(2), FilterState::LifeSpan::Request);
  EXPECT_EQ(2, filterState().getDataMutable<SimpleType>("test_2")->access());
}

TEST_F(FilterStateImplTest, IndexedFilterStateBasicCrud) {
  const std::string name = std::string(FilterState::indexToName(FilterStateIndex::LocalReplyOwner));

  // Test basic set/get by index
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(42),
                               FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::LocalReplyOwner));
  EXPECT_EQ(42, filterState()
                    .getIndexedDataReadOnly<SimpleType>(FilterStateIndex::LocalReplyOwner)
                    ->access());
  EXPECT_EQ(
      42,
      filterState().getIndexedDataMutable<SimpleType>(FilterStateIndex::LocalReplyOwner)->access());

  // Test set by name (legacy) and retrieve by index (transparent optimization)
  resetFilterState();
  filterState().setData(name, std::make_shared<SimpleType>(100),
                        FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::LocalReplyOwner));
  EXPECT_EQ(100, filterState()
                     .getIndexedDataReadOnly<SimpleType>(FilterStateIndex::LocalReplyOwner)
                     ->access());

  // Test set by index and retrieve by name (transparent optimization)
  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(200),
                               FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasData<SimpleType>(name));
  EXPECT_EQ(200, filterState().getDataReadOnly<SimpleType>(name)->access());

  // Legacy Name-Based Mutable Retrieval of Indexed Data
  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(500),
                               FilterState::LifeSpan::FilterChain);
  auto* obj_mutable = filterState().getDataMutable<SimpleType>(name);
  ASSERT_NE(nullptr, obj_mutable);
  EXPECT_EQ(500, obj_mutable->access());

  // hasDataWithName legacy check with an indexed key name
  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(42),
                               FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasDataWithName(name));
}

TEST_F(FilterStateImplTest, IndexedFilterStateParentPropagation) {
  const std::string name = std::string(FilterState::indexToName(FilterStateIndex::LocalReplyOwner));

  // Test parent propagation of indexed data (Read-only)
  auto parent_state = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  parent_state->setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(200),
                               FilterState::LifeSpan::Connection);
  auto child_state =
      std::make_shared<FilterStateImpl>(parent_state, FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(child_state->hasIndexedData(FilterStateIndex::LocalReplyOwner));
  EXPECT_EQ(
      200,
      child_state->getIndexedDataReadOnly<SimpleType>(FilterStateIndex::LocalReplyOwner)->access());

  // Test parent propagation of indexed data (Mutable/Shared)
  auto parent_shared = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  parent_shared->setIndexedData(FilterStateIndex::LocalReplyOwner,
                                std::make_shared<SimpleType>(600),
                                FilterState::LifeSpan::Connection);
  FilterStateImpl child_shared(parent_shared, FilterState::LifeSpan::FilterChain);
  auto* child_mutable =
      child_shared.getIndexedDataMutable<SimpleType>(FilterStateIndex::LocalReplyOwner);
  ASSERT_NE(nullptr, child_mutable);
  EXPECT_EQ(600, child_mutable->access());

  // hasDataAtOrAboveLifeSpan parent traversal
  auto parent_state_2 = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  FilterStateImpl child_state_2(parent_state_2, FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(child_state_2.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
  parent_state_2->setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(1),
                                 FilterState::LifeSpan::Connection);
  EXPECT_TRUE(child_state_2.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
}

TEST_F(FilterStateImplTest, IndexedFilterStateUpstreamSharing) {
  const std::string name = std::string(FilterState::indexToName(FilterStateIndex::LocalReplyOwner));

  // Test objectsSharedWithUpstreamConnection (SharedWithUpstreamConnection)
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(300),
                               FilterState::LifeSpan::FilterChain,
                               StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  auto shared_objects = filterState().objectsSharedWithUpstreamConnection();
  ASSERT_EQ(1u, shared_objects->size());
  EXPECT_EQ(name, shared_objects->at(0).name_);

  // Test objectsSharedWithUpstreamConnection (SharedWithUpstreamConnectionOnce)
  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(300),
                               FilterState::LifeSpan::FilterChain,
                               StreamSharingMayImpactPooling::SharedWithUpstreamConnectionOnce);
  shared_objects = filterState().objectsSharedWithUpstreamConnection();
  ASSERT_EQ(1u, shared_objects->size());
  EXPECT_EQ(name, shared_objects->at(0).name_);

  // Test objectsSharedWithUpstreamConnection (None)
  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(300),
                               FilterState::LifeSpan::FilterChain,
                               StreamSharingMayImpactPooling::None);
  shared_objects = filterState().objectsSharedWithUpstreamConnection();
  EXPECT_TRUE(shared_objects->empty());
}

TEST_F(FilterStateImplTest, IndexedFilterStateDoubleSetConflict) {
  // 1. Conflict: parent/longer lifespan set first, then child/shorter lifespan set second
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(1),
                               FilterState::LifeSpan::Connection);
  EXPECT_ENVOY_BUG(filterState().setIndexedData(FilterStateIndex::LocalReplyOwner,
                                                std::make_shared<SimpleType>(2),
                                                FilterState::LifeSpan::FilterChain),
                   "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  // 2. Conflict: with a real parent instance
  auto parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  parent->setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(1),
                         FilterState::LifeSpan::Connection);
  FilterStateImpl child(parent, FilterState::LifeSpan::FilterChain);
  EXPECT_ENVOY_BUG(child.setIndexedData(FilterStateIndex::LocalReplyOwner,
                                        std::make_shared<SimpleType>(2),
                                        FilterState::LifeSpan::FilterChain),
                   "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  // 3. Conflict: child/shorter lifespan set first, then parent/longer lifespan set second
  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(1),
                               FilterState::LifeSpan::FilterChain);
  EXPECT_ENVOY_BUG(filterState().setIndexedData(FilterStateIndex::LocalReplyOwner,
                                                std::make_shared<SimpleType>(2),
                                                FilterState::LifeSpan::Connection),
                   "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");
}

TEST_F(FilterStateImplTest, IndexedFilterStateLazyAllocation) {
  // Verifies the lazy allocation string map edge cases and boundary checks
  // No parent, no map initialized
  {
    FilterStateImpl fresh_state(FilterState::LifeSpan::FilterChain);
    EXPECT_EQ(nullptr, fresh_state.getDataReadOnlyGeneric("some_custom_key"));
    EXPECT_EQ(nullptr, fresh_state.getDataSharedMutableGeneric("some_custom_key"));
  }

  // With parent, no map initialized on child
  auto parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  FilterStateImpl child(parent, FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(nullptr, child.getDataReadOnlyGeneric("some_custom_key"));

  // Parent has the custom key
  parent->setData("some_custom_key", std::make_shared<SimpleType>(123),
                  FilterState::LifeSpan::Connection);
  auto* obj = child.getDataReadOnly<SimpleType>("some_custom_key");
  ASSERT_NE(nullptr, obj);
  EXPECT_EQ(123, obj->access());

  // Map is initialized on child, parent is not null, query non-existent key
  child.setData("child_only_key", std::make_shared<SimpleType>(999),
                FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(nullptr, child.getDataReadOnlyGeneric("non_existent_key"));
  EXPECT_EQ(nullptr, child.getDataSharedMutableGeneric("non_existent_key"));
}

TEST_F(FilterStateImplTest, IndexedFilterStateUtilities) {
  const FilterStateIndex invalid_index = static_cast<FilterStateIndex>(FilterStateIndexCount);

  // Verify invalid index handling (out of bounds)
  EXPECT_FALSE(filterState().hasIndexedData(invalid_index));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnlyGeneric(invalid_index));
  EXPECT_EQ(nullptr, filterState().getIndexedDataSharedMutableGeneric(invalid_index));

  // setIndexedData with invalid index should return immediately with no-op
  filterState().setIndexedData(invalid_index, std::make_shared<SimpleType>(500),
                               FilterState::LifeSpan::FilterChain);

  // indexToName boundary checks
  EXPECT_EQ("", FilterState::indexToName(invalid_index));
  EXPECT_EQ("", FilterState::indexToName(static_cast<FilterStateIndex>(99)));

  // nameToIndex direct checks for invalid keys
  EXPECT_FALSE(FilterState::nameToIndex("non_existent_key").has_value());

  // nameToIndex and indexToName mapping checks for NetworkNamespace
  EXPECT_EQ(FilterStateIndex::NetworkNamespace,
            FilterState::nameToIndex("envoy.network.network_namespace"));
  EXPECT_EQ("envoy.network.network_namespace",
            FilterState::indexToName(FilterStateIndex::NetworkNamespace));
}

TEST_F(FilterStateImplTest, EnsureParentMaterializesParentOnceAndReturnsNullAtTopSpan) {
  FilterStateImpl fc(FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(nullptr, fc.parent());

  FilterStateSharedPtr req = fc.ensureParent();
  ASSERT_NE(nullptr, req);
  EXPECT_EQ(FilterState::LifeSpan::Request, req->lifeSpan());
  EXPECT_EQ(req.get(), fc.parent().get());
  EXPECT_EQ(req.get(), fc.ensureParent().get());

  FilterStateImpl top(FilterState::LifeSpan::TopSpan);
  EXPECT_EQ(nullptr, top.ensureParent());
}

TEST_F(FilterStateImplTest, LocalLookupHelpersDoNotTraverseParentAndPreserveNullValues) {
  auto parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Request);
  parent->setData("parent_only", std::make_shared<SimpleType>(1), FilterState::LifeSpan::Request);
  parent->setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(2),
                         FilterState::LifeSpan::Request);

  FilterStateImpl child(parent, FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(child.hasLocalData());
  EXPECT_FALSE(child.hasLocalDataWithName("parent_only"));
  EXPECT_FALSE(child.hasLocalIndexedData(FilterStateIndex::LocalReplyOwner));
  EXPECT_EQ(std::nullopt, child.getLocalDataReadOnlyGeneric("parent_only"));
  EXPECT_EQ(std::nullopt, child.getLocalDataSharedMutableGeneric("parent_only"));
  EXPECT_EQ(std::nullopt,
            child.getLocalIndexedDataReadOnlyGeneric(FilterStateIndex::LocalReplyOwner));
  EXPECT_EQ(std::nullopt,
            child.getLocalIndexedDataSharedMutableGeneric(FilterStateIndex::LocalReplyOwner));
  bool is_canonical = true;
  EXPECT_EQ(std::nullopt, child.getLocalIndexedDataReadOnlyCanonical(
                              FilterStateIndex::LocalReplyOwner, is_canonical));
  EXPECT_EQ(std::nullopt, child.getLocalIndexedDataMutableCanonical(
                              FilterStateIndex::LocalReplyOwner, is_canonical));

  child.setData("child_only", std::make_shared<SimpleType>(3), FilterState::LifeSpan::FilterChain);
  child.setData("child_null", nullptr, FilterState::LifeSpan::FilterChain);
  child.setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<Network::UpstreamServerName>("local.example.com"),
      FilterState::LifeSpan::FilterChain);
  child.setIndexedData(FilterStateIndex::OriginalConnectPort, nullptr,
                       FilterState::LifeSpan::FilterChain);

  EXPECT_TRUE(child.hasLocalData());
  EXPECT_TRUE(child.hasLocalDataWithName("child_only"));
  EXPECT_TRUE(child.hasLocalDataWithName("child_null"));
  EXPECT_TRUE(
      child.hasLocalDataWithName(FilterState::indexToName(FilterStateIndex::UpstreamServerName)));
  EXPECT_TRUE(child.hasLocalIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_TRUE(child.hasLocalIndexedData(FilterStateIndex::OriginalConnectPort));

  auto local_ro = child.getLocalDataReadOnlyGeneric("child_only");
  ASSERT_TRUE(local_ro.has_value());
  EXPECT_EQ(3, dynamic_cast<const SimpleType*>(*local_ro)->access());

  // Local canonical lookup reports canonical status accurately.
  bool ro_canonical = false;
  auto local_canon_ro = child.getLocalIndexedDataReadOnlyCanonical(
      FilterStateIndex::UpstreamServerName, ro_canonical);
  ASSERT_TRUE(local_canon_ro.has_value());
  EXPECT_TRUE(ro_canonical);
  EXPECT_EQ("local.example.com",
            static_cast<const Network::UpstreamServerName*>(*local_canon_ro)->value());

  bool mut_canonical = false;
  auto local_canon_mut = child.getLocalIndexedDataMutableCanonical(
      FilterStateIndex::UpstreamServerName, mut_canonical);
  ASSERT_TRUE(local_canon_mut.has_value());
  EXPECT_TRUE(mut_canonical);

  // Locally stored nullptr returns an engaged optional holding nullptr (not std::nullopt).
  auto local_null_ro = child.getLocalDataReadOnlyGeneric("child_null");
  ASSERT_TRUE(local_null_ro.has_value());
  EXPECT_EQ(nullptr, *local_null_ro);
  auto local_null_mut = child.getLocalDataSharedMutableGeneric("child_null");
  ASSERT_TRUE(local_null_mut.has_value());
  EXPECT_EQ(nullptr, *local_null_mut);

  auto local_idx_null =
      child.getLocalIndexedDataReadOnlyGeneric(FilterStateIndex::OriginalConnectPort);
  ASSERT_TRUE(local_idx_null.has_value());
  EXPECT_EQ(nullptr, *local_idx_null);
  bool null_canonical = true;
  auto local_idx_null_canon = child.getLocalIndexedDataReadOnlyCanonical(
      FilterStateIndex::OriginalConnectPort, null_canonical);
  ASSERT_TRUE(local_idx_null_canon.has_value());
  EXPECT_FALSE(null_canonical);
  EXPECT_EQ(nullptr, *local_idx_null_canon);
}

TEST_F(FilterStateImplTest, MoveLocalIntoTransfersLocalEntriesEmptiesSourceAndIsReentrancySafe) {
  auto parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Request);
  parent->setData("req_key", std::make_shared<SimpleType>(20), FilterState::LifeSpan::Request);
  parent->setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_shared<SimpleType>(50),
                         FilterState::LifeSpan::Request);

  FilterStateImpl source(parent, FilterState::LifeSpan::FilterChain);
  source.setData("fc_key", std::make_shared<SimpleType>(10), FilterState::LifeSpan::FilterChain,
                 StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  source.setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<Network::UpstreamServerName>("canonical.example.com"),
      FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  source.setIndexedData(FilterStateIndex::OriginalConnectPort, std::make_shared<SimpleType>(40),
                        FilterState::LifeSpan::FilterChain);

  // Self-move is a safe no-op.
  source.moveLocalInto(source);
  EXPECT_TRUE(source.hasLocalDataWithName("fc_key"));

  FilterStateImpl target(FilterState::LifeSpan::FilterChain);
  source.moveLocalInto(target);

  // Only local entries moved; parent Request entries were NOT copied and source is now empty.
  EXPECT_FALSE(source.hasLocalData());
  EXPECT_FALSE(source.hasLocalDataWithName("fc_key"));
  EXPECT_FALSE(source.hasLocalIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_EQ(10, target.getDataReadOnly<SimpleType>("fc_key")->access());
  EXPECT_TRUE(isCanonicalReadOnly(target, FilterStateIndex::UpstreamServerName));
  EXPECT_EQ("canonical.example.com",
            target.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>()->value());
  EXPECT_FALSE(isCanonicalReadOnly(target, FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(
      40,
      target.getIndexedDataReadOnly<SimpleType>(FilterStateIndex::OriginalConnectPort)->access());
  EXPECT_FALSE(target.hasDataWithName("req_key"));
  EXPECT_FALSE(target.hasIndexedData(FilterStateIndex::LocalReplyOwner));
  EXPECT_EQ(2u, target.objectsSharedWithUpstreamConnection()->size());

  // Moving a FilterChain entry onto a target holding that key at Request triggers
  // FilterStateAccessViolation while still emptying source.
  FilterStateImpl conflict_source(FilterState::LifeSpan::FilterChain);
  conflict_source.setData("fc_key", std::make_shared<SimpleType>(77),
                          FilterState::LifeSpan::FilterChain);
  FilterStateImpl conflict_target(FilterState::LifeSpan::FilterChain);
  conflict_target.setData("fc_key", std::make_shared<SimpleType>(99),
                          FilterState::LifeSpan::Request);
  EXPECT_ENVOY_BUG(conflict_source.moveLocalInto(conflict_target), "FilterStateAccessViolation");
#if defined(NDEBUG) || defined(ENVOY_CONFIG_COVERAGE)
  EXPECT_FALSE(conflict_source.hasLocalData());
#endif

  // Guard against re-entrant destructors: an overwritten object's destructor observing source sees
  // it already empty.
  class ReentrantDestructorObject : public FilterState::Object {
  public:
    ReentrantDestructorObject(FilterStateImpl& src, bool& observed_empty)
        : src_(src), observed_empty_(observed_empty) {}
    ~ReentrantDestructorObject() override { observed_empty_ = !src_.hasLocalData(); }

  private:
    FilterStateImpl& src_;
    bool& observed_empty_;
  };

  FilterStateImpl reentrant_source(FilterState::LifeSpan::FilterChain);
  FilterStateImpl reentrant_target(FilterState::LifeSpan::FilterChain);
  bool observed_empty = false;
  reentrant_target.setData(
      "reentrant", std::make_shared<ReentrantDestructorObject>(reentrant_source, observed_empty),
      FilterState::LifeSpan::FilterChain);
  reentrant_source.setData("reentrant", std::make_shared<SimpleType>(123),
                           FilterState::LifeSpan::FilterChain);
  reentrant_source.moveLocalInto(reentrant_target);
  EXPECT_TRUE(observed_empty);
  EXPECT_EQ(123, reentrant_target.getDataReadOnly<SimpleType>("reentrant")->access());
}

TEST_F(FilterStateImplTest, ClearData) {
  // Clearing an absent key at a longer life span must not allocate a parent.
  filterState().clearData("missing", FilterState::LifeSpan::Connection);
  EXPECT_EQ(nullptr, filterState().parent());

  filterState().setData("test_1", std::make_shared<SimpleType>(1),
                        FilterState::LifeSpan::FilterChain,
                        StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  ASSERT_TRUE(filterState().hasDataWithName("test_1"));
  ASSERT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  ASSERT_EQ(1u, filterState().objectsSharedWithUpstreamConnection()->size());

  // Clearing at a longer life span does not remove a FilterChain-scoped entry.
  filterState().clearData("test_1", FilterState::LifeSpan::Connection);
  EXPECT_TRUE(filterState().hasDataWithName("test_1"));

  filterState().clearData("test_1", FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(filterState().hasDataWithName("test_1"));
  EXPECT_EQ(nullptr, filterState().getDataReadOnly<SimpleType>("test_1"));
  EXPECT_FALSE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  EXPECT_TRUE(filterState().objectsSharedWithUpstreamConnection()->empty());

  // Clearing at FilterChain does not affect a Connection-scoped parent entry.
  filterState().setData("conn_key", std::make_shared<SimpleType>(42),
                        FilterState::LifeSpan::Connection);
  filterState().clearData("conn_key", FilterState::LifeSpan::FilterChain);
  ASSERT_TRUE(filterState().hasDataWithName("conn_key"));
  EXPECT_EQ(42, filterState().getDataReadOnly<SimpleType>("conn_key")->access());

  // Clearing at Connection removes the parent entry.
  filterState().clearData("conn_key", FilterState::LifeSpan::Connection);
  EXPECT_FALSE(filterState().hasDataWithName("conn_key"));
  EXPECT_FALSE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
}

TEST_F(FilterStateImplTest, ClearIndexedData) {
  const FilterStateIndex invalid_index = static_cast<FilterStateIndex>(FilterStateIndexCount);
  filterState().clearIndexedData(invalid_index, FilterState::LifeSpan::FilterChain);

  // Clearing an absent indexed key at a longer life span must not allocate a parent.
  filterState().clearIndexedData(FilterStateIndex::UpstreamServerName,
                                 FilterState::LifeSpan::Connection);
  EXPECT_EQ(nullptr, filterState().parent());

  filterState().setIndexedData(FilterStateIndex::UpstreamServerName,
                               std::make_shared<SimpleType>(10), FilterState::LifeSpan::FilterChain,
                               StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  ASSERT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
  ASSERT_TRUE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  ASSERT_EQ(1u, filterState().objectsSharedWithUpstreamConnection()->size());

  // Clearing at a longer life span leaves the FilterChain entry intact.
  filterState().clearIndexedData(FilterStateIndex::UpstreamServerName,
                                 FilterState::LifeSpan::Connection);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));

  // Clearing via clearIndexedData removes the slot and decrements indexed_count_.
  filterState().clearIndexedData(FilterStateIndex::UpstreamServerName,
                                 FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_FALSE(filterState().hasDataWithName(
      FilterState::indexToName(FilterStateIndex::UpstreamServerName)));
  EXPECT_EQ(nullptr,
            filterState().getIndexedDataReadOnly<SimpleType>(FilterStateIndex::UpstreamServerName));
  EXPECT_FALSE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  EXPECT_TRUE(filterState().objectsSharedWithUpstreamConnection()->empty());

  // After clearing at FilterChain, setting the same index at Connection succeeds without conflict.
  filterState().setIndexedData(FilterStateIndex::UpstreamServerName,
                               std::make_shared<SimpleType>(20), FilterState::LifeSpan::Connection);
  ASSERT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_EQ(20, filterState()
                    .getIndexedDataReadOnly<SimpleType>(FilterStateIndex::UpstreamServerName)
                    ->access());

  // Clearing at FilterChain does not remove the Connection-scoped entry.
  filterState().clearIndexedData(FilterStateIndex::UpstreamServerName,
                                 FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));

  // Clearing by string name routes to clearIndexedData.
  filterState().clearData(FilterState::indexToName(FilterStateIndex::UpstreamServerName),
                          FilterState::LifeSpan::Connection);
  EXPECT_FALSE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_FALSE(filterState().hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
}

TEST_F(FilterStateImplTest, TypedIndexedFilterStateBasicCrud) {
  const std::string name =
      std::string(FilterState::indexToName(FilterStateIndex::OriginalConnectPort));

  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<Router::OriginalConnectPort>(
                         FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutable<Router::OriginalConnectPort>(
                         FilterStateIndex::OriginalConnectPort));

  // Nullptr writes store a null entry (matching unindexed setData()) across compile-time,
  // legacy runtime-indexed, and string-keyed APIs, overwriting any earlier same-lifespan value.
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(42), FilterState::LifeSpan::FilterChain);
  ASSERT_NE(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
  filterState().setData(name, nullptr, FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::OriginalConnectPort));
  EXPECT_TRUE(filterState().hasDataWithName(name));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(nullptr, filterState().getDataReadOnlyGeneric(name));

  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      nullptr, FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::OriginalConnectPort));
  EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
  EXPECT_ENVOY_BUG(
      filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
          std::make_shared<Router::OriginalConnectPort>(1), FilterState::LifeSpan::Connection),
      "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::OriginalConnectPort, nullptr,
                               FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());

  // Nullptr at a child lifespan shadows a canonical parent object (matching unindexed setData()).
  {
    auto null_parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
    FilterStateImpl null_child(null_parent, FilterState::LifeSpan::FilterChain);
    null_child.setIndexedData<FilterStateIndex::OriginalConnectPort>(
        nullptr, FilterState::LifeSpan::FilterChain);
    null_parent->setIndexedData<FilterStateIndex::OriginalConnectPort>(
        std::make_shared<Router::OriginalConnectPort>(8080), FilterState::LifeSpan::Connection);
    EXPECT_EQ(nullptr, null_child.getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
    EXPECT_EQ(nullptr, null_child.getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>());
    EXPECT_EQ(
        8080u,
        null_parent->getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>()->value());
  }

  // Test basic set/get by compile-time index (marked canonical for static_cast).
  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(42), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::OriginalConnectPort));
  EXPECT_TRUE(isCanonicalReadOnly(filterState(), FilterStateIndex::OriginalConnectPort));
  EXPECT_TRUE(isCanonicalMutable(filterState(), FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(42u,
            filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>()->value());
  EXPECT_EQ(42u,
            filterState().getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>()->value());

  // Test set by name (legacy) with matching bound type: slot is unmarked and typed getters
  // retrieve it via dynamic_cast fallback.
  resetFilterState();
  filterState().setData(name, std::make_shared<Router::OriginalConnectPort>(100),
                        FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::OriginalConnectPort));
  EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(100u,
            filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>()->value());
  EXPECT_EQ(100u,
            filterState().getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>()->value());

  // Test set by compile-time index and retrieve by name (transparent optimization).
  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(200), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasData<Router::OriginalConnectPort>(name));
  EXPECT_EQ(200u, filterState().getDataReadOnly<Router::OriginalConnectPort>(name)->value());

  // Legacy name-based mutable retrieval of typed indexed data.
  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(500), FilterState::LifeSpan::FilterChain);
  auto* obj_mutable = filterState().getDataMutable<Router::OriginalConnectPort>(name);
  ASSERT_NE(nullptr, obj_mutable);
  EXPECT_EQ(500u, obj_mutable->value());

  // hasDataWithName legacy check with a typed indexed key.
  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(42), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasDataWithName(name));

  // Backwards-compatible runtime-indexed overloads store objects unmarked in the single indexed
  // slot so compile-time typed getters fall back to dynamic_cast while generic getters return any
  // stored Object.
  resetFilterState();
  filterState().setIndexedData(FilterStateIndex::OriginalConnectPort,
                               std::make_shared<Router::OriginalConnectPort>(77),
                               FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(77u,
            filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>()->value());
  EXPECT_EQ(77u, filterState()
                     .getIndexedDataReadOnly<Router::OriginalConnectPort>(
                         FilterStateIndex::OriginalConnectPort)
                     ->value());
  EXPECT_EQ(77u, filterState()
                     .getIndexedDataMutable<Router::OriginalConnectPort>(
                         FilterStateIndex::OriginalConnectPort)
                     ->value());
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<SimpleType>(
                         FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(nullptr,
            filterState().getIndexedDataMutable<SimpleType>(FilterStateIndex::OriginalConnectPort));

  // Same-lifespan overwrite from canonical to non-canonical via legacy setIndexedData clears the
  // canonical bit while remaining readable through generic, legacy, and by-name getters.
  filterState().setIndexedData(FilterStateIndex::OriginalConnectPort,
                               std::make_shared<SimpleType>(99),
                               FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::OriginalConnectPort));
  EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>());
  EXPECT_NE(nullptr,
            filterState().getIndexedDataReadOnlyGeneric(FilterStateIndex::OriginalConnectPort));
  EXPECT_NE(nullptr,
            filterState().getIndexedDataMutableGeneric(FilterStateIndex::OriginalConnectPort));
  EXPECT_NE(nullptr, filterState().getIndexedDataSharedMutableGeneric(
                         FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<Router::OriginalConnectPort>(
                         FilterStateIndex::OriginalConnectPort));
  ASSERT_NE(nullptr, filterState().getIndexedDataReadOnly<SimpleType>(
                         FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(99, filterState()
                    .getIndexedDataReadOnly<SimpleType>(FilterStateIndex::OriginalConnectPort)
                    ->access());
}

TEST_F(FilterStateImplTest, IndexedFilterStateMismatchedStringWriteSafety) {
  const std::string name =
      std::string(FilterState::indexToName(FilterStateIndex::UpstreamServerName));

  // Writing an unrelated Object subtype via string setData leaves the indexed slot unmarked, so
  // typed getters fall back to dynamic_cast and return nullptr, while generic/by-name getters and
  // hasIndexedData still observe the stored Object.
  filterState().setData(name, std::make_shared<SimpleType>(77), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::UpstreamServerName));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutable<FilterStateIndex::UpstreamServerName>());
  EXPECT_NE(nullptr,
            filterState().getIndexedDataReadOnlyGeneric(FilterStateIndex::UpstreamServerName));
  EXPECT_NE(nullptr,
            filterState().getIndexedDataSharedMutableGeneric(FilterStateIndex::UpstreamServerName));

  // Name-based lookup still sees the stored SimpleType object.
  EXPECT_TRUE(filterState().hasDataWithName(name));
  ASSERT_NE(nullptr, filterState().getDataReadOnly<SimpleType>(name));
  EXPECT_EQ(77, filterState().getDataReadOnly<SimpleType>(name)->access());
  EXPECT_EQ(77, filterState().getDataMutable<SimpleType>(name)->access());

  // Same-lifespan overwrite with compile-time setIndexedData marks the slot canonical.
  filterState().setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<Network::UpstreamServerName>("example.com"),
      FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_TRUE(isCanonicalReadOnly(filterState(), FilterStateIndex::UpstreamServerName));
  EXPECT_EQ("example.com",
            filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>()->value());
  EXPECT_NE(nullptr,
            filterState().getIndexedDataSharedMutableGeneric(FilterStateIndex::UpstreamServerName));
  EXPECT_EQ(nullptr, filterState().getDataReadOnly<SimpleType>(name));

  // Same-lifespan overwrite back to an unrelated type clears the canonical bit while keeping
  // hasIndexedData consistent with key occupancy.
  filterState().setData(name, std::make_shared<SimpleType>(88), FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::UpstreamServerName));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
  EXPECT_EQ(88, filterState().getDataReadOnly<SimpleType>(name)->access());

  // A local non-canonical object must shadow any canonical object later written directly to a
  // parent FilterState so typed indexed getters agree with by-name lookups.
  {
    auto shadow_parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
    FilterStateImpl shadow_child(shadow_parent, FilterState::LifeSpan::FilterChain);
    shadow_child.setData(name, std::make_shared<SimpleType>(33),
                         FilterState::LifeSpan::FilterChain);
    shadow_parent->setIndexedData<FilterStateIndex::UpstreamServerName>(
        std::make_shared<Network::UpstreamServerName>("parent.example.com"),
        FilterState::LifeSpan::Connection);
    EXPECT_EQ(nullptr, shadow_child.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
    EXPECT_EQ(nullptr, shadow_child.getIndexedDataMutable<FilterStateIndex::UpstreamServerName>());
    EXPECT_FALSE(isCanonicalReadOnly(shadow_child, FilterStateIndex::UpstreamServerName));
    EXPECT_FALSE(isCanonicalMutable(shadow_child, FilterStateIndex::UpstreamServerName));
    EXPECT_EQ(nullptr, shadow_child.getDataReadOnly<Network::UpstreamServerName>(name));
    ASSERT_NE(nullptr, shadow_child.getDataReadOnly<SimpleType>(name));
    EXPECT_EQ(33, shadow_child.getDataReadOnly<SimpleType>(name)->access());
    EXPECT_EQ(shadow_child.getDataReadOnlyGeneric(name),
              shadow_child.getIndexedDataReadOnlyGeneric(FilterStateIndex::UpstreamServerName));
    EXPECT_EQ(shadow_child.getDataMutableGeneric(name),
              shadow_child.getIndexedDataMutableGeneric(FilterStateIndex::UpstreamServerName));
    ASSERT_NE(nullptr,
              shadow_parent->getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
    EXPECT_EQ(
        "parent.example.com",
        shadow_parent->getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>()->value());
  }

  // A non-canonical object held at a longer lifespan must read as present to hasIndexedData() on
  // shorter-lifespan children so guards like router auto_sni / auto_san_validation do not attempt
  // a conflicting FilterChain write and trigger ENVOY_BUG.
  auto parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  FilterStateImpl child(parent, FilterState::LifeSpan::FilterChain);
  // Three-level miss (FilterChain -> Request -> Connection) on well-known keys returns nullptr.
  EXPECT_EQ(nullptr, child.getDataReadOnlyGeneric(name));
  EXPECT_EQ(nullptr, child.getDataSharedMutableGeneric(name));

  parent->setData(name, std::make_shared<SimpleType>(55), FilterState::LifeSpan::Connection);
  parent->setData(FilterState::indexToName(FilterStateIndex::UpstreamSubjectAltNames),
                  std::make_shared<SimpleType>(56), FilterState::LifeSpan::Connection);
  EXPECT_TRUE(child.hasIndexedData(FilterStateIndex::UpstreamServerName));
  EXPECT_TRUE(child.hasIndexedData(FilterStateIndex::UpstreamSubjectAltNames));
  EXPECT_EQ(nullptr, child.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
  EXPECT_EQ(nullptr, child.getIndexedDataReadOnly<FilterStateIndex::UpstreamSubjectAltNames>());
  EXPECT_EQ(55, child.getDataReadOnly<SimpleType>(name)->access());
  EXPECT_EQ(55, child.getDataMutable<SimpleType>(name)->access());
  EXPECT_EQ(56, child
                    .getDataReadOnly<SimpleType>(
                        FilterState::indexToName(FilterStateIndex::UpstreamSubjectAltNames))
                    ->access());
  EXPECT_EQ(56, child
                    .getDataMutable<SimpleType>(
                        FilterState::indexToName(FilterStateIndex::UpstreamSubjectAltNames))
                    ->access());

  // Verify runtime mismatched-type string writes are stored unmarked and return nullptr from typed
  // getters for every index.
  resetFilterState();
  expectMismatchedStringWriteUnmarked<FilterStateIndex::LocalReplyOwner>(filterState());
  expectMismatchedStringWriteUnmarked<FilterStateIndex::UpstreamServerName>(filterState());
  expectMismatchedStringWriteUnmarked<FilterStateIndex::UpstreamSocketOptions>(filterState());
  expectMismatchedStringWriteUnmarked<FilterStateIndex::UpstreamSubjectAltNames>(filterState());
  expectMismatchedStringWriteUnmarked<FilterStateIndex::NetworkNamespace>(filterState());
  expectMismatchedStringWriteUnmarked<FilterStateIndex::OriginalConnectPort>(filterState());
}

TEST_F(FilterStateImplTest, TypedIndexedFilterStateParentPropagation) {
  // Test parent propagation of typed indexed data (Read-only).
  auto parent_state = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  parent_state->setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(200), FilterState::LifeSpan::Connection);
  auto child_state =
      std::make_shared<FilterStateImpl>(parent_state, FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(child_state->hasIndexedData(FilterStateIndex::OriginalConnectPort));
  EXPECT_TRUE(isCanonicalReadOnly(*child_state, FilterStateIndex::OriginalConnectPort));
  EXPECT_TRUE(isCanonicalMutable(*child_state, FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(200u,
            child_state->getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>()->value());

  // Typed write promoted from a shorter-lifespan child to a longer-lifespan parent must stay
  // canonical when read back through the child (both with lazy and pre-existing parents).
  FilterStateImpl lazy_child(FilterState::LifeSpan::FilterChain);
  lazy_child.setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<Network::UpstreamServerName>("promoted.example.com"),
      FilterState::LifeSpan::Connection);
  EXPECT_TRUE(isCanonicalReadOnly(lazy_child, FilterStateIndex::UpstreamServerName));
  EXPECT_TRUE(isCanonicalMutable(lazy_child, FilterStateIndex::UpstreamServerName));
  ASSERT_NE(nullptr, lazy_child.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
  EXPECT_EQ("promoted.example.com",
            lazy_child.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>()->value());

  auto explicit_parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  FilterStateImpl explicit_child(explicit_parent, FilterState::LifeSpan::FilterChain);
  explicit_child.setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<Network::UpstreamServerName>("explicit-parent.example.com"),
      FilterState::LifeSpan::Connection);
  EXPECT_TRUE(isCanonicalReadOnly(explicit_child, FilterStateIndex::UpstreamServerName));
  EXPECT_TRUE(isCanonicalMutable(explicit_child, FilterStateIndex::UpstreamServerName));
  EXPECT_TRUE(isCanonicalReadOnly(*explicit_parent, FilterStateIndex::UpstreamServerName));
  ASSERT_NE(nullptr, explicit_child.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
  EXPECT_EQ("explicit-parent.example.com",
            explicit_child.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>()->value());

  // Contrast with a by-name write promoted to a parent: it must remain unmarked.
  explicit_child.setData(Network::UpstreamSubjectAltNames::key(),
                         std::make_shared<Network::UpstreamSubjectAltNames>(
                             std::vector<std::string>{"san.example.com"}),
                         FilterState::LifeSpan::Connection);
  EXPECT_FALSE(isCanonicalReadOnly(explicit_child, FilterStateIndex::UpstreamSubjectAltNames));
  EXPECT_FALSE(isCanonicalMutable(explicit_child, FilterStateIndex::UpstreamSubjectAltNames));
  ASSERT_NE(nullptr,
            explicit_child.getIndexedDataReadOnly<FilterStateIndex::UpstreamSubjectAltNames>());
  EXPECT_EQ(
      std::vector<std::string>{"san.example.com"},
      explicit_child.getIndexedDataReadOnly<FilterStateIndex::UpstreamSubjectAltNames>()->value());

  // Test parent propagation of typed indexed data (Mutable/Shared).
  auto parent_shared = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  parent_shared->setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(600), FilterState::LifeSpan::Connection);
  FilterStateImpl child_shared(parent_shared, FilterState::LifeSpan::FilterChain);
  auto* child_mutable = child_shared.getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>();
  ASSERT_NE(nullptr, child_mutable);
  EXPECT_EQ(600u, child_mutable->value());
  auto child_shared_obj =
      child_shared.getIndexedDataSharedMutableGeneric(FilterStateIndex::OriginalConnectPort);
  ASSERT_NE(nullptr, child_shared_obj);
  EXPECT_EQ(child_mutable, child_shared_obj.get());

  // hasDataAtOrAboveLifeSpan parent traversal with typed indexed data.
  auto parent_state_2 = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  FilterStateImpl child_state_2(parent_state_2, FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(child_state_2.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
  parent_state_2->setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(1), FilterState::LifeSpan::Connection);
  EXPECT_TRUE(child_state_2.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
}

TEST_F(FilterStateImplTest, TypedIndexedFilterStateUpstreamSharing) {
  const std::string name = std::string(FilterState::indexToName(FilterStateIndex::LocalReplyOwner));

  filterState().setIndexedData<FilterStateIndex::LocalReplyOwner>(
      std::make_shared<Http::LocalReplyOwnerObject>("owner"), FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  auto shared_objects = filterState().objectsSharedWithUpstreamConnection();
  ASSERT_EQ(1u, shared_objects->size());
  EXPECT_EQ(name, shared_objects->at(0).name_);

  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::LocalReplyOwner>(
      std::make_shared<Http::LocalReplyOwnerObject>("owner"), FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling::SharedWithUpstreamConnectionOnce);
  shared_objects = filterState().objectsSharedWithUpstreamConnection();
  ASSERT_EQ(1u, shared_objects->size());
  EXPECT_EQ(name, shared_objects->at(0).name_);

  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::LocalReplyOwner>(
      std::make_shared<Http::LocalReplyOwnerObject>("owner"), FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling::None);
  shared_objects = filterState().objectsSharedWithUpstreamConnection();
  EXPECT_TRUE(shared_objects->empty());
}

TEST_F(FilterStateImplTest, TypedIndexedFilterStateDoubleSetConflict) {
  const std::string name =
      std::string(FilterState::indexToName(FilterStateIndex::OriginalConnectPort));

  // 1. Conflict: parent/longer lifespan set first, then child/shorter lifespan set second.
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(1), FilterState::LifeSpan::Connection);
  EXPECT_ENVOY_BUG(
      filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
          std::make_shared<Router::OriginalConnectPort>(2), FilterState::LifeSpan::FilterChain),
      "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  // 2. Conflict: with a real parent instance.
  auto parent = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  parent->setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(1), FilterState::LifeSpan::Connection);
  FilterStateImpl child(parent, FilterState::LifeSpan::FilterChain);
  EXPECT_ENVOY_BUG(
      child.setIndexedData<FilterStateIndex::OriginalConnectPort>(
          std::make_shared<Router::OriginalConnectPort>(2), FilterState::LifeSpan::FilterChain),
      "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  // 3. Conflict: child/shorter lifespan set first, then parent/longer lifespan set second.
  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(1), FilterState::LifeSpan::FilterChain);
  EXPECT_ENVOY_BUG(
      filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
          std::make_shared<Router::OriginalConnectPort>(2), FilterState::LifeSpan::Connection),
      "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  // 4. Conflicts between untyped setData/setIndexedData and typed setIndexedData.
  resetFilterState();
  filterState().setData(name, std::make_shared<SimpleType>(1), FilterState::LifeSpan::FilterChain);
  EXPECT_ENVOY_BUG(
      filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
          std::make_shared<Router::OriginalConnectPort>(2), FilterState::LifeSpan::Connection),
      "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  resetFilterState();
  filterState().setData(name, std::make_shared<SimpleType>(1), FilterState::LifeSpan::Connection);
  EXPECT_ENVOY_BUG(
      filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
          std::make_shared<Router::OriginalConnectPort>(2), FilterState::LifeSpan::FilterChain),
      "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(1), FilterState::LifeSpan::FilterChain);
  EXPECT_ENVOY_BUG(filterState().setData(name, std::make_shared<SimpleType>(2),
                                         FilterState::LifeSpan::Connection),
                   "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");

  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(1), FilterState::LifeSpan::FilterChain);
  EXPECT_ENVOY_BUG(filterState().setIndexedData(FilterStateIndex::OriginalConnectPort,
                                                std::make_shared<SimpleType>(2),
                                                FilterState::LifeSpan::Connection),
                   "FilterStateAccessViolation: FilterState::setIndexedData<T> called twice");
}

TEST_F(FilterStateImplTest, IndexedFilterStateTypeValidationUtilities) {
  const FilterStateIndex invalid_index = static_cast<FilterStateIndex>(FilterStateIndexCount);
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutableGeneric(invalid_index));
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnly<SimpleType>(invalid_index));
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutable<SimpleType>(invalid_index));
  bool is_canonical = true;
  EXPECT_EQ(nullptr, filterState().getIndexedDataReadOnlyCanonical(invalid_index, is_canonical));
  EXPECT_FALSE(is_canonical);
  is_canonical = true;
  EXPECT_EQ(nullptr, filterState().getIndexedDataMutableCanonical(invalid_index, is_canonical));
  EXPECT_FALSE(is_canonical);

  // Verify indexToName and nameToIndex match each canonical class's key definition.
  const std::array<std::pair<FilterStateIndex, absl::string_view>, 6> expected_keys = {{
      {FilterStateIndex::LocalReplyOwner, Http::LocalReplyFilterStateKey},
      {FilterStateIndex::UpstreamServerName, Network::UpstreamServerName::key()},
      {FilterStateIndex::UpstreamSocketOptions, Network::UpstreamSocketOptionsFilterState::key()},
      {FilterStateIndex::UpstreamSubjectAltNames, Network::UpstreamSubjectAltNames::key()},
      {FilterStateIndex::NetworkNamespace, Network::DownstreamNetworkNamespace::key()},
      {FilterStateIndex::OriginalConnectPort, Router::OriginalConnectPort::key()},
  }};
  for (const auto& [index, key] : expected_keys) {
    EXPECT_EQ(key, FilterState::indexToName(index));
    EXPECT_EQ(index, FilterState::nameToIndex(key));
  }
}

TEST_F(FilterStateImplTest, IndexedFilterStateDualObjectBaseCanonicalization) {
  class DualObjectPrefix : public FilterState::Object {
  public:
    explicit DualObjectPrefix(int prefix_value) : prefix_value_(prefix_value) {}
    int prefixValue() const { return prefix_value_; }

  private:
    int prefix_value_;
  };

  class DualObjectUpstreamServerName : public DualObjectPrefix, public Network::UpstreamServerName {
  public:
    DualObjectUpstreamServerName(int prefix_value, absl::string_view server_name, bool& destroyed)
        : DualObjectPrefix(prefix_value), Network::UpstreamServerName(server_name),
          destroyed_(destroyed) {}
    ~DualObjectUpstreamServerName() override { destroyed_ = true; }

  private:
    bool& destroyed_;
  };

  const absl::string_view key = Network::UpstreamServerName::key();
  bool destroyed = false;

  {
    auto dual = std::make_shared<DualObjectUpstreamServerName>(42, "dual.example.com", destroyed);
    const auto* expected_sni = static_cast<const Network::UpstreamServerName*>(dual.get());
    const auto* expected_prefix = static_cast<const DualObjectPrefix*>(dual.get());

    std::shared_ptr<FilterState::Object> via_other_base(dual,
                                                        static_cast<DualObjectPrefix*>(dual.get()));
    std::shared_ptr<FilterState::Object> via_canonical_base(
        dual, static_cast<Network::UpstreamServerName*>(dual.get()));
    ASSERT_NE(via_other_base.get(), via_canonical_base.get());

    // 1. Insert via string setData through the non-canonical Object base; the slot stays unmarked
    // so typed getters fall back to dynamic_cast and cross-cast to UpstreamServerName.
    filterState().setData(key, via_other_base, FilterState::LifeSpan::FilterChain);
    EXPECT_TRUE(filterState().hasIndexedData(FilterStateIndex::UpstreamServerName));
    EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::UpstreamServerName));
    const auto* ro_sni =
        filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>();
    ASSERT_EQ(expected_sni, ro_sni);
    EXPECT_EQ("dual.example.com", ro_sni->value());
    auto* mut_sni = filterState().getIndexedDataMutable<FilterStateIndex::UpstreamServerName>();
    ASSERT_EQ(expected_sni, mut_sni);
    EXPECT_EQ("dual.example.com", mut_sni->value());

    // Both bases remain reachable via dynamic_cast-based lookups.
    const auto* ro_prefix = filterState().getDataReadOnly<DualObjectPrefix>(key);
    ASSERT_EQ(expected_prefix, ro_prefix);
    EXPECT_EQ(42, ro_prefix->prefixValue());
    EXPECT_EQ(expected_sni, filterState().getDataReadOnly<Network::UpstreamServerName>(key));
    EXPECT_EQ(expected_prefix, filterState().getIndexedDataReadOnly<DualObjectPrefix>(
                                   FilterStateIndex::UpstreamServerName));
    EXPECT_EQ(expected_prefix, filterState().getIndexedDataMutable<DualObjectPrefix>(
                                   FilterStateIndex::UpstreamServerName));

    // 2. Insert via legacy runtime-indexed setIndexedData through the non-canonical Object base.
    resetFilterState();
    filterState().setIndexedData(FilterStateIndex::UpstreamServerName, via_other_base,
                                 FilterState::LifeSpan::FilterChain);
    EXPECT_FALSE(isCanonicalReadOnly(filterState(), FilterStateIndex::UpstreamServerName));
    const auto* legacy_ro_sni =
        filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>();
    ASSERT_EQ(expected_sni, legacy_ro_sni);
    EXPECT_EQ("dual.example.com", legacy_ro_sni->value());
    EXPECT_EQ(expected_prefix, filterState().getDataReadOnly<DualObjectPrefix>(key));

    // 3. Insert via compile-time setIndexedData<UpstreamServerName>; static conversion selects
    // UpstreamServerName's own Object base and marks the slot canonical for static_cast lookup.
    resetFilterState();
    filterState().setIndexedData<FilterStateIndex::UpstreamServerName>(
        dual, FilterState::LifeSpan::FilterChain);
    EXPECT_TRUE(isCanonicalReadOnly(filterState(), FilterStateIndex::UpstreamServerName));
    ASSERT_EQ(expected_sni,
              filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
    ASSERT_EQ(expected_sni,
              filterState().getIndexedDataMutable<FilterStateIndex::UpstreamServerName>());
    EXPECT_EQ(expected_prefix, filterState().getDataReadOnly<DualObjectPrefix>(key));

    // Verify ownership is retained by the stored shared_ptr inside FilterStateImpl.
    EXPECT_FALSE(destroyed);
  }
  EXPECT_FALSE(destroyed);
  resetFilterState();
  EXPECT_TRUE(destroyed);
}

TEST_F(FilterStateImplTest, IndexedFilterStateReentrantDestructorOverwrite) {
  class ReentrantUpstreamServerName : public Network::UpstreamServerName {
  public:
    ReentrantUpstreamServerName(absl::string_view name, FilterState& state,
                                std::function<void(FilterState&)> on_destroy)
        : Network::UpstreamServerName(name), state_(state), on_destroy_(std::move(on_destroy)) {}
    ~ReentrantUpstreamServerName() override {
      if (on_destroy_) {
        on_destroy_(state_);
      }
    }

  private:
    FilterState& state_;
    std::function<void(FilterState&)> on_destroy_;
  };

  // 1. Overwriting a canonical entry with a non-canonical entry must update is_canonical_ and
  // stream_sharing_ before running the previous object's destructor.
  bool observed_in_destructor = false;
  filterState().setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<ReentrantUpstreamServerName>(
          "old.example.com", filterState(),
          [&observed_in_destructor](FilterState& state) {
            observed_in_destructor = true;
            bool is_canonical = true;
            const auto* obj = state.getIndexedDataReadOnlyCanonical(
                FilterStateIndex::UpstreamServerName, is_canonical);
            EXPECT_NE(nullptr, obj);
            EXPECT_FALSE(is_canonical);
            EXPECT_EQ(nullptr,
                      state.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
            ASSERT_NE(nullptr,
                      state.getDataReadOnly<SimpleType>(Network::UpstreamServerName::key()));
            EXPECT_EQ(
                77,
                state.getDataReadOnly<SimpleType>(Network::UpstreamServerName::key())->access());
          }),
      FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling::SharedWithUpstreamConnection);

  filterState().setData(Network::UpstreamServerName::key(), std::make_shared<SimpleType>(77),
                        FilterState::LifeSpan::FilterChain, StreamSharingMayImpactPooling::None);
  EXPECT_TRUE(observed_in_destructor);
  EXPECT_TRUE(filterState().objectsSharedWithUpstreamConnection()->empty());

  // 2. A re-entrant write from the previous object's destructor must not be clobbered by stale
  // metadata updates from the outer overwrite.
  resetFilterState();
  filterState().setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<ReentrantUpstreamServerName>(
          "first.example.com", filterState(),
          [](FilterState& state) {
            state.setIndexedData<FilterStateIndex::UpstreamServerName>(
                std::make_shared<Network::UpstreamServerName>("from-destructor.example.com"),
                FilterState::LifeSpan::FilterChain,
                StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
          }),
      FilterState::LifeSpan::FilterChain, StreamSharingMayImpactPooling::None);

  filterState().setData(Network::UpstreamServerName::key(), std::make_shared<SimpleType>(12),
                        FilterState::LifeSpan::FilterChain, StreamSharingMayImpactPooling::None);
  EXPECT_TRUE(isCanonicalReadOnly(filterState(), FilterStateIndex::UpstreamServerName));
  ASSERT_NE(nullptr, filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>());
  EXPECT_EQ("from-destructor.example.com",
            filterState().getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>()->value());
  EXPECT_EQ(1u, filterState().objectsSharedWithUpstreamConnection()->size());

  // 3. Unindexed setData() overwrite must also stay safe when the previous object's destructor
  // re-enters setData(), inserts enough keys to trigger map reallocation, and writes back to the
  // same key.
  class ReentrantSimpleType : public SimpleType {
  public:
    ReentrantSimpleType(int value, FilterState& state, std::function<void(FilterState&)> on_destroy)
        : SimpleType(value), state_(state), on_destroy_(std::move(on_destroy)) {}
    ~ReentrantSimpleType() override {
      if (on_destroy_) {
        on_destroy_(state_);
      }
    }

  private:
    FilterState& state_;
    std::function<void(FilterState&)> on_destroy_;
  };

  resetFilterState();
  bool unindexed_observed_in_destructor = false;
  filterState().setData(
      "unindexed_reentrant_key",
      std::make_shared<ReentrantSimpleType>(
          1, filterState(),
          [&unindexed_observed_in_destructor](FilterState& state) {
            unindexed_observed_in_destructor = true;
            ASSERT_NE(nullptr, state.getDataReadOnly<SimpleType>("unindexed_reentrant_key"));
            EXPECT_EQ(2, state.getDataReadOnly<SimpleType>("unindexed_reentrant_key")->access());
            // Insert additional keys to force flat_hash_map growth/reallocation, then overwrite
            // the original key; the outer setData() must not clobber or dereference stale storage.
            for (int i = 0; i < 64; ++i) {
              state.setData("rehash_trigger_" + std::to_string(i), std::make_shared<SimpleType>(i),
                            FilterState::LifeSpan::FilterChain);
            }
            state.setData("unindexed_reentrant_key", std::make_shared<SimpleType>(3),
                          FilterState::LifeSpan::FilterChain,
                          StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
          }),
      FilterState::LifeSpan::FilterChain, StreamSharingMayImpactPooling::None);

  filterState().setData("unindexed_reentrant_key", std::make_shared<SimpleType>(2),
                        FilterState::LifeSpan::FilterChain, StreamSharingMayImpactPooling::None);
  EXPECT_TRUE(unindexed_observed_in_destructor);
  ASSERT_NE(nullptr, filterState().getDataReadOnly<SimpleType>("unindexed_reentrant_key"));
  EXPECT_EQ(3, filterState().getDataReadOnly<SimpleType>("unindexed_reentrant_key")->access());
  ASSERT_EQ(1u, filterState().objectsSharedWithUpstreamConnection()->size());
  EXPECT_EQ("unindexed_reentrant_key",
            filterState().objectsSharedWithUpstreamConnection()->at(0).name_);
}

TEST_F(FilterStateImplTest, SetIndexedDataGenericOutOfRangeNoOp) {
  class ExposedFilterStateImpl : public FilterStateImpl {
  public:
    using FilterStateImpl::FilterStateImpl;
    using FilterStateImpl::setIndexedDataGeneric;
  };

  ExposedFilterStateImpl state(FilterState::LifeSpan::FilterChain);
  const auto invalid_index = static_cast<FilterStateIndex>(FilterStateIndexCount);
  state.setIndexedDataGeneric(invalid_index, std::make_shared<SimpleType>(1),
                              FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(state.hasIndexedData(invalid_index));
  EXPECT_FALSE(state.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
}

TEST_F(FilterStateImplTest, MinimalFilterStateSubclassCompatibility) {
  // Verifies external FilterState subclasses do not need to override setIndexedDataGeneric or
  // getIndexedData*Canonical, and that default implementations safely fall back to dynamic_cast
  // for both canonical and non-canonical objects.
  class MinimalFilterState : public FilterState {
  public:
    explicit MinimalFilterState(FilterStateSharedPtr inner) : inner_(std::move(inner)) {}

    void setData(absl::string_view data_name, std::shared_ptr<Object> data, LifeSpan life_span,
                 StreamSharingMayImpactPooling stream_sharing) override {
      inner_->setData(data_name, std::move(data), life_span, stream_sharing);
    }
    void clearData(absl::string_view data_name, LifeSpan life_span) override {
      inner_->clearData(data_name, life_span);
    }
    const Object* getDataReadOnlyGeneric(absl::string_view data_name) const override {
      return inner_->getDataReadOnlyGeneric(data_name);
    }
    Object* getDataMutableGeneric(absl::string_view data_name) override {
      return inner_->getDataMutableGeneric(data_name);
    }
    std::shared_ptr<Object> getDataSharedMutableGeneric(absl::string_view data_name) override {
      return inner_->getDataSharedMutableGeneric(data_name);
    }
    bool hasDataWithName(absl::string_view data_name) const override {
      return inner_->hasDataWithName(data_name);
    }
    bool hasDataAtOrAboveLifeSpan(LifeSpan life_span) const override {
      return inner_->hasDataAtOrAboveLifeSpan(life_span);
    }
    LifeSpan lifeSpan() const override { return inner_->lifeSpan(); }
    FilterStateSharedPtr parent() const override { return inner_->parent(); }
    ObjectsPtr objectsSharedWithUpstreamConnection() const override {
      return inner_->objectsSharedWithUpstreamConnection();
    }
    void setIndexedData(FilterStateIndex index, std::shared_ptr<Object> data, LifeSpan life_span,
                        StreamSharingMayImpactPooling stream_sharing) override {
      inner_->setIndexedData(index, std::move(data), life_span, stream_sharing);
    }
    void clearIndexedData(FilterStateIndex index, LifeSpan life_span) override {
      inner_->clearIndexedData(index, life_span);
    }
    const Object* getIndexedDataReadOnlyGeneric(FilterStateIndex index) const override {
      return inner_->getIndexedDataReadOnlyGeneric(index);
    }
    Object* getIndexedDataMutableGeneric(FilterStateIndex index) override {
      return inner_->getIndexedDataMutableGeneric(index);
    }
    std::shared_ptr<Object> getIndexedDataSharedMutableGeneric(FilterStateIndex index) override {
      return inner_->getIndexedDataSharedMutableGeneric(index);
    }
    bool hasIndexedData(FilterStateIndex index) const override {
      return inner_->hasIndexedData(index);
    }

  private:
    FilterStateSharedPtr inner_;
  };

  auto inner = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::FilterChain);
  MinimalFilterState wrapper(inner);
  FilterState& fs = wrapper;

  fs.setIndexedData<FilterStateIndex::OriginalConnectPort>(
      std::make_shared<Router::OriginalConnectPort>(8443), FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(isCanonicalReadOnly(fs, FilterStateIndex::OriginalConnectPort));
  EXPECT_FALSE(isCanonicalMutable(fs, FilterStateIndex::OriginalConnectPort));
  ASSERT_NE(nullptr, fs.getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(8443u, fs.getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>()->value());
  ASSERT_NE(nullptr, fs.getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(8443u, fs.getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>()->value());
  ASSERT_NE(nullptr, fs.getIndexedDataReadOnly<Router::OriginalConnectPort>(
                         FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(8443u, fs.getIndexedDataReadOnly<Router::OriginalConnectPort>(
                         FilterStateIndex::OriginalConnectPort)
                       ->value());

  // Non-canonical writes through MinimalFilterState must safely return nullptr from typed getters
  // while remaining readable through runtime-indexed and by-name getters.
  fs.setData(Router::OriginalConnectPort::key(), std::make_shared<SimpleType>(55),
             FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(nullptr, fs.getIndexedDataReadOnly<FilterStateIndex::OriginalConnectPort>());
  EXPECT_EQ(nullptr, fs.getIndexedDataMutable<FilterStateIndex::OriginalConnectPort>());
  ASSERT_NE(nullptr, fs.getIndexedDataReadOnly<SimpleType>(FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(55,
            fs.getIndexedDataReadOnly<SimpleType>(FilterStateIndex::OriginalConnectPort)->access());
  ASSERT_NE(nullptr, fs.getIndexedDataMutable<SimpleType>(FilterStateIndex::OriginalConnectPort));
  EXPECT_EQ(55,
            fs.getIndexedDataMutable<SimpleType>(FilterStateIndex::OriginalConnectPort)->access());
}

} // namespace StreamInfo
} // namespace Envoy
