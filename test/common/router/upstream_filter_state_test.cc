#include <memory>
#include <optional>
#include <string>

#include "envoy/router/string_accessor.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/common/assert.h"
#include "source/common/network/upstream_server_name.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/router/upstream_filter_state.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Router {
namespace {

using StreamInfo::FilterState;
using StreamInfo::FilterStateImpl;
using StreamInfo::FilterStateIndex;
using StreamInfo::FilterStateSharedPtr;

class SimpleIntObject : public FilterState::Object {
public:
  explicit SimpleIntObject(int value) : value_(value) {}

  int value() const { return value_; }
  void setValue(int value) { value_ = value; }

  std::optional<std::string> serializeAsString() const override { return std::to_string(value_); }

private:
  int value_;
};

class UpstreamFilterStateTest : public testing::Test {
public:
  UpstreamFilterStateTest() {
    Assert::resetEnvoyBugCountersForTest();
    downstream_fs_ = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::FilterChain);
  }

protected:
  FilterStateSharedPtr downstream_fs_;
};

TEST_F(UpstreamFilterStateTest, ReadThroughHierarchyLocalShadowingAndLateDownstreamWrites) {
  downstream_fs_->setData("ds_fc", std::make_unique<StringAccessorImpl>("from_ds_fc"),
                          FilterState::LifeSpan::FilterChain);
  downstream_fs_->setData("ds_req", std::make_unique<StringAccessorImpl>("from_ds_req"),
                          FilterState::LifeSpan::Request);
  downstream_fs_->setData("ds_conn", std::make_unique<StringAccessorImpl>("from_ds_conn"),
                          FilterState::LifeSpan::Connection);
  downstream_fs_->setData("shared_key", std::make_unique<StringAccessorImpl>("from_downstream"),
                          FilterState::LifeSpan::FilterChain);

  UpstreamFilterState ufs(downstream_fs_);
  EXPECT_EQ(FilterState::LifeSpan::FilterChain, ufs.lifeSpan());
  EXPECT_EQ(downstream_fs_->parent().get(), ufs.parent().get());

  // Reads fall back to downstream across FilterChain, Request, and Connection.
  EXPECT_TRUE(ufs.hasDataWithName("ds_fc"));
  EXPECT_TRUE(ufs.hasDataWithName("ds_req"));
  EXPECT_TRUE(ufs.hasDataWithName("ds_conn"));
  EXPECT_FALSE(ufs.hasDataWithName("non_existent"));
  EXPECT_EQ("from_ds_fc", ufs.getDataReadOnly<StringAccessor>("ds_fc")->asString());
  EXPECT_EQ("from_ds_req", ufs.getDataReadOnly<StringAccessor>("ds_req")->asString());
  EXPECT_EQ("from_ds_conn", ufs.getDataReadOnly<StringAccessor>("ds_conn")->asString());
  EXPECT_EQ("from_downstream", ufs.getDataReadOnly<StringAccessor>("shared_key")->asString());

  // Late downstream FilterChain writes (e.g. during decodeData) are immediately visible without
  // taking a snapshot.
  downstream_fs_->setData("late_ds_fc", std::make_unique<StringAccessorImpl>("from_late_ds"),
                          FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(ufs.hasDataWithName("late_ds_fc"));
  EXPECT_EQ("from_late_ds", ufs.getDataReadOnly<StringAccessor>("late_ds_fc")->asString());

  // Local attempt FilterChain write shadows downstream without mutating downstream pre-commit.
  ufs.setData("shared_key", std::make_unique<StringAccessorImpl>("from_local_attempt"),
              FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("from_local_attempt", ufs.getDataReadOnly<StringAccessor>("shared_key")->asString());
  EXPECT_EQ("from_downstream",
            downstream_fs_->getDataReadOnly<StringAccessor>("shared_key")->asString());

  // Local nullptr write at FilterChain shadows downstream without falling through.
  ufs.setData("ds_fc", nullptr, FilterState::LifeSpan::FilterChain);
  EXPECT_TRUE(ufs.hasDataWithName("ds_fc"));
  EXPECT_EQ(nullptr, ufs.getDataReadOnlyGeneric("ds_fc"));
  EXPECT_EQ(nullptr, ufs.getDataMutableGeneric("ds_fc"));
  EXPECT_EQ(nullptr, ufs.getDataSharedMutableGeneric("ds_fc"));
  EXPECT_EQ("from_ds_fc", downstream_fs_->getDataReadOnly<StringAccessor>("ds_fc")->asString());
}

TEST_F(UpstreamFilterStateTest, MutableFallbackToDownstream) {
  downstream_fs_->setData("ds_mutable", std::make_unique<SimpleIntObject>(10),
                          FilterState::LifeSpan::Request);

  UpstreamFilterState ufs(downstream_fs_);

  // Preserves FilterState invariant: hasData<T>(k) -> getDataMutable<T>(k).
  ASSERT_TRUE(ufs.hasData<SimpleIntObject>("ds_mutable"));
  SimpleIntObject* ds_mut = ufs.getDataMutable<SimpleIntObject>("ds_mutable");
  ASSERT_NE(nullptr, ds_mut);
  EXPECT_EQ(10, ds_mut->value());
  ds_mut->setValue(15);
  EXPECT_EQ(15, downstream_fs_->getDataReadOnly<SimpleIntObject>("ds_mutable")->value());

  auto ds_shared = ufs.getDataSharedMutableGeneric("ds_mutable");
  ASSERT_NE(nullptr, ds_shared);

  // Non-existent key returns nullptr.
  EXPECT_EQ(nullptr, ufs.getDataMutable<SimpleIntObject>("missing"));
  EXPECT_EQ(nullptr, ufs.getDataSharedMutableGeneric("missing"));
}

// Failed retry attempts discard FilterChain writes while sharing Request writes across attempts
// via the shared downstream Request parent tier.
TEST_F(UpstreamFilterStateTest,
       RetryIsolationDiscardsFailedFilterChainAndSharesRequestAcrossAttempts) {
  downstream_fs_->setData("existing_fc", std::make_unique<StringAccessorImpl>("ds_fc_initial"),
                          FilterState::LifeSpan::FilterChain);
  downstream_fs_->setData("existing_req", std::make_unique<StringAccessorImpl>("ds_req_initial"),
                          FilterState::LifeSpan::Request);

  UpstreamFilterState attempt1(downstream_fs_);
  attempt1.setData("existing_fc", std::make_unique<StringAccessorImpl>("attempt1_fc_override"),
                   FilterState::LifeSpan::FilterChain);
  attempt1.setData("existing_req", std::make_unique<StringAccessorImpl>("attempt1_req_override"),
                   FilterState::LifeSpan::Request);
  attempt1.setData("attempt1_only_fc", std::make_unique<StringAccessorImpl>("attempt1_fc_val"),
                   FilterState::LifeSpan::FilterChain);
  attempt1.setData("attempt1_only_req", std::make_unique<StringAccessorImpl>("attempt1_req_val"),
                   FilterState::LifeSpan::Request);

  // Within Attempt 1, both FilterChain and Request entries are visible.
  EXPECT_EQ("attempt1_fc_override",
            attempt1.getDataReadOnly<StringAccessor>("existing_fc")->asString());
  EXPECT_EQ("attempt1_req_override",
            attempt1.getDataReadOnly<StringAccessor>("existing_req")->asString());
  EXPECT_TRUE(attempt1.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::FilterChain));
  EXPECT_TRUE(attempt1.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Request));

  // Attempt 1 fails without commitToDownstream(): FilterChain writes are discarded, while Request
  // writes persisted directly to downstream_fs_'s shared Request tier for Attempt 2.
  EXPECT_EQ("ds_fc_initial",
            downstream_fs_->getDataReadOnly<StringAccessor>("existing_fc")->asString());
  EXPECT_EQ("attempt1_req_override",
            downstream_fs_->getDataReadOnly<StringAccessor>("existing_req")->asString());
  EXPECT_FALSE(downstream_fs_->hasDataWithName("attempt1_only_fc"));
  EXPECT_EQ("attempt1_req_val",
            downstream_fs_->getDataReadOnly<StringAccessor>("attempt1_only_req")->asString());

  UpstreamFilterState attempt2(downstream_fs_);
  EXPECT_EQ("ds_fc_initial", attempt2.getDataReadOnly<StringAccessor>("existing_fc")->asString());
  EXPECT_EQ("attempt1_req_override",
            attempt2.getDataReadOnly<StringAccessor>("existing_req")->asString());
  EXPECT_FALSE(attempt2.hasDataWithName("attempt1_only_fc"));
  EXPECT_EQ("attempt1_req_val",
            attempt2.getDataReadOnly<StringAccessor>("attempt1_only_req")->asString());
}

TEST_F(UpstreamFilterStateTest, ConnectionAndTopSpanWriteDirectlyToDownstreamConnection) {
  UpstreamFilterState ufs(downstream_fs_);

  ufs.setData("client_conn", std::make_unique<SimpleIntObject>(42),
              FilterState::LifeSpan::Connection);
  ufs.setData("client_top", std::make_unique<SimpleIntObject>(99), FilterState::LifeSpan::TopSpan);
  EXPECT_TRUE(ufs.hasDataWithName("client_conn"));
  EXPECT_TRUE(ufs.hasDataAtOrAboveLifeSpan(FilterState::LifeSpan::Connection));
  EXPECT_EQ(
      42,
      downstream_fs_->parent()->parent()->getDataReadOnly<SimpleIntObject>("client_conn")->value());
  EXPECT_EQ(
      99,
      downstream_fs_->parent()->parent()->getDataReadOnly<SimpleIntObject>("client_top")->value());
}

TEST_F(UpstreamFilterStateTest, CommitToDownstreamMergesFilterChainAndPreservesRequestLifespan) {
  downstream_fs_->setData("ds_fc", std::make_unique<StringAccessorImpl>("ds_fc_init"),
                          FilterState::LifeSpan::FilterChain);
  downstream_fs_->setData("ds_req", std::make_unique<StringAccessorImpl>("ds_req_init"),
                          FilterState::LifeSpan::Request);
  downstream_fs_->setData("untouched", std::make_unique<StringAccessorImpl>("ds_untouched"),
                          FilterState::LifeSpan::Request);

  UpstreamFilterState ufs(downstream_fs_);
  ufs.setData("ds_fc", std::make_unique<StringAccessorImpl>("up_fc_override"),
              FilterState::LifeSpan::FilterChain);
  ufs.setData("ds_req", std::make_unique<StringAccessorImpl>("up_req_override"),
              FilterState::LifeSpan::Request);
  ufs.setData("new_fc", std::make_unique<StringAccessorImpl>("up_new_fc"),
              FilterState::LifeSpan::FilterChain);
  ufs.setData("new_req", std::make_unique<StringAccessorImpl>("up_new_req"),
              FilterState::LifeSpan::Request);

  // Request writes write through immediately, whereas FilterChain writes stage until commit.
  EXPECT_EQ("ds_fc_init", downstream_fs_->getDataReadOnly<StringAccessor>("ds_fc")->asString());
  EXPECT_FALSE(downstream_fs_->hasDataWithName("new_fc"));
  EXPECT_EQ("up_req_override",
            downstream_fs_->getDataReadOnly<StringAccessor>("ds_req")->asString());
  EXPECT_EQ("up_new_req", downstream_fs_->getDataReadOnly<StringAccessor>("new_req")->asString());

  EXPECT_FALSE(ufs.committedToDownstream());
  ufs.commitToDownstream();
  EXPECT_TRUE(ufs.committedToDownstream());

  // Calling commitToDownstream() again is an idempotent no-op.
  ufs.commitToDownstream();

  EXPECT_EQ("up_fc_override", downstream_fs_->getDataReadOnly<StringAccessor>("ds_fc")->asString());
  EXPECT_EQ("up_req_override",
            downstream_fs_->getDataReadOnly<StringAccessor>("ds_req")->asString());
  EXPECT_EQ("up_new_fc", downstream_fs_->getDataReadOnly<StringAccessor>("new_fc")->asString());
  EXPECT_EQ("up_new_req", downstream_fs_->getDataReadOnly<StringAccessor>("new_req")->asString());
  EXPECT_EQ("ds_untouched",
            downstream_fs_->getDataReadOnly<StringAccessor>("untouched")->asString());

  // Verify that Request-scoped entries survive recreateStream (internal redirect), whereas
  // FilterChain entries do not.
  FilterStateImpl recreated_fs(downstream_fs_->parent(), FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("up_req_override", recreated_fs.getDataReadOnly<StringAccessor>("ds_req")->asString());
  EXPECT_EQ("up_new_req", recreated_fs.getDataReadOnly<StringAccessor>("new_req")->asString());
  EXPECT_EQ("ds_untouched", recreated_fs.getDataReadOnly<StringAccessor>("untouched")->asString());
  EXPECT_FALSE(recreated_fs.hasDataWithName("ds_fc"));
  EXPECT_FALSE(recreated_fs.hasDataWithName("new_fc"));
}

TEST_F(UpstreamFilterStateTest, CommitToDownstreamWhenDownstreamHasConnectionLifeSpan) {
  // In TcpProxy tunneling, downstream_fs_ itself has LifeSpan::Connection.
  auto tcp_downstream_fs = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  tcp_downstream_fs->setData("existing_key", std::make_unique<StringAccessorImpl>("initial"),
                             FilterState::LifeSpan::Connection);

  UpstreamFilterState ufs(tcp_downstream_fs);
  EXPECT_EQ(FilterState::LifeSpan::Connection, ufs.lifeSpan());
  EXPECT_EQ(nullptr, ufs.parent());

  ufs.setData("existing_key", std::make_unique<StringAccessorImpl>("overwritten"),
              FilterState::LifeSpan::FilterChain);
  ufs.setData("new_key", std::make_unique<StringAccessorImpl>("added"),
              FilterState::LifeSpan::Request);

  ufs.commitToDownstream();
  EXPECT_EQ("overwritten",
            tcp_downstream_fs->getDataReadOnly<StringAccessor>("existing_key")->asString());
  EXPECT_EQ("added", tcp_downstream_fs->getDataReadOnly<StringAccessor>("new_key")->asString());

  // Post-commit write-through also works when downstream is Connection-scoped.
  ufs.setData("post_commit_key", std::make_unique<StringAccessorImpl>("post_commit"),
              FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("post_commit",
            tcp_downstream_fs->getDataReadOnly<StringAccessor>("post_commit_key")->asString());
}

TEST_F(UpstreamFilterStateTest, CommitToDownstreamIsReentrancySafe) {
  class ReentrantObject : public FilterState::Object {
  public:
    explicit ReentrantObject(UpstreamFilterState& ufs, bool& saw_committed)
        : ufs_(ufs), saw_committed_(saw_committed) {}
    ~ReentrantObject() override {
      saw_committed_ = ufs_.committedToDownstream();
      ufs_.setData("from_dtor", std::make_shared<SimpleIntObject>(77),
                   FilterState::LifeSpan::FilterChain);
    }

  private:
    UpstreamFilterState& ufs_;
    bool& saw_committed_;
  };

  UpstreamFilterState ufs(downstream_fs_);
  bool saw_committed = false;
  downstream_fs_->setData("key", std::make_shared<ReentrantObject>(ufs, saw_committed),
                          FilterState::LifeSpan::FilterChain);
  ufs.setData("key", std::make_shared<SimpleIntObject>(42), FilterState::LifeSpan::FilterChain);

  ufs.commitToDownstream();
  EXPECT_TRUE(saw_committed);
  EXPECT_EQ(42, downstream_fs_->getDataReadOnly<SimpleIntObject>("key")->value());
  EXPECT_EQ(77, downstream_fs_->getDataReadOnly<SimpleIntObject>("from_dtor")->value());
}

TEST_F(UpstreamFilterStateTest, PostCommitWriteThroughAndDirectDownstreamOverwriteVisibility) {
  downstream_fs_->setData("key_fc", std::make_unique<StringAccessorImpl>("initial_fc"),
                          FilterState::LifeSpan::FilterChain);
  downstream_fs_->setData("key_req", std::make_unique<StringAccessorImpl>("initial_req"),
                          FilterState::LifeSpan::Request);

  UpstreamFilterState ufs(downstream_fs_);
  ufs.setData("key_fc", std::make_unique<StringAccessorImpl>("pre_commit_fc"),
              FilterState::LifeSpan::FilterChain);
  ufs.commitToDownstream();
  EXPECT_EQ("pre_commit_fc", downstream_fs_->getDataReadOnly<StringAccessor>("key_fc")->asString());

  // Direct downstream overwrites after commit are immediately visible on UpstreamFilterState
  // (never shadowed by stale pre-commit entries).
  downstream_fs_->setData("key_fc", std::make_unique<StringAccessorImpl>("direct_ds_overwrite"),
                          FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("direct_ds_overwrite", ufs.getDataReadOnly<StringAccessor>("key_fc")->asString());

  // Post-commit writes to existing keys and new keys write through immediately at their lifespan.
  ufs.setData("key_fc", std::make_unique<StringAccessorImpl>("post_commit_fc"),
              FilterState::LifeSpan::FilterChain);
  ufs.setData("key_req", std::make_unique<StringAccessorImpl>("post_commit_req"),
              FilterState::LifeSpan::Request);
  ufs.setData("new_fc", std::make_unique<StringAccessorImpl>("new_post_fc"),
              FilterState::LifeSpan::FilterChain);
  ufs.setData("new_req", std::make_unique<StringAccessorImpl>("new_post_req"),
              FilterState::LifeSpan::Request);

  EXPECT_EQ("post_commit_fc",
            downstream_fs_->getDataReadOnly<StringAccessor>("key_fc")->asString());
  EXPECT_EQ("post_commit_req",
            downstream_fs_->getDataReadOnly<StringAccessor>("key_req")->asString());
  EXPECT_EQ("new_post_fc", downstream_fs_->getDataReadOnly<StringAccessor>("new_fc")->asString());
  EXPECT_EQ("new_post_req", downstream_fs_->getDataReadOnly<StringAccessor>("new_req")->asString());

  FilterStateImpl recreated_fs(downstream_fs_->parent(), FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("post_commit_req", recreated_fs.getDataReadOnly<StringAccessor>("key_req")->asString());
  EXPECT_EQ("new_post_req", recreated_fs.getDataReadOnly<StringAccessor>("new_req")->asString());
  EXPECT_FALSE(recreated_fs.hasDataWithName("new_fc"));
}

TEST_F(UpstreamFilterStateTest, IndexedDataFullLifecycle) {
  constexpr auto kServerNameIdx = FilterStateIndex::UpstreamServerName;
  constexpr auto kLocalReplyIdx = FilterStateIndex::LocalReplyOwner;
  constexpr auto kConnectPortIdx = FilterStateIndex::OriginalConnectPort;

  downstream_fs_->setIndexedData(kServerNameIdx,
                                 std::make_unique<StringAccessorImpl>("ds.example.com"),
                                 FilterState::LifeSpan::FilterChain);
  downstream_fs_->setIndexedData(kLocalReplyIdx, std::make_unique<SimpleIntObject>(1),
                                 FilterState::LifeSpan::Request);

  UpstreamFilterState attempt1(downstream_fs_);
  // Read-through for indexed data.
  EXPECT_TRUE(attempt1.hasIndexedData(kServerNameIdx));
  EXPECT_TRUE(attempt1.hasDataWithName("envoy.network.upstream_server_name"));
  EXPECT_EQ("ds.example.com",
            attempt1.getIndexedDataReadOnly<StringAccessor>(kServerNameIdx)->asString());

  // Mutable fallback for indexed data.
  ASSERT_NE(nullptr, attempt1.getIndexedDataMutable<SimpleIntObject>(kLocalReplyIdx));
  ASSERT_NE(nullptr, attempt1.getIndexedDataSharedMutableGeneric(kLocalReplyIdx));
  attempt1.getIndexedDataMutable<SimpleIntObject>(kLocalReplyIdx)->setValue(2);
  EXPECT_EQ(2, downstream_fs_->getIndexedDataReadOnly<SimpleIntObject>(kLocalReplyIdx)->value());

  // Failed attempt stages FilterChain indexed writes locally and discards them, while Request
  // indexed writes write through immediately and share across attempts.
  attempt1.setIndexedData(kServerNameIdx,
                          std::make_unique<StringAccessorImpl>("attempt1.example.com"),
                          FilterState::LifeSpan::FilterChain);
  attempt1.setIndexedData(kLocalReplyIdx, std::make_unique<SimpleIntObject>(10),
                          FilterState::LifeSpan::Request);
  EXPECT_EQ("attempt1.example.com",
            attempt1.getIndexedDataReadOnly<StringAccessor>(kServerNameIdx)->asString());
  EXPECT_EQ(10, attempt1.getIndexedDataReadOnly<SimpleIntObject>(kLocalReplyIdx)->value());
  EXPECT_EQ("ds.example.com",
            downstream_fs_->getIndexedDataReadOnly<StringAccessor>(kServerNameIdx)->asString());
  EXPECT_EQ(10, downstream_fs_->getIndexedDataReadOnly<SimpleIntObject>(kLocalReplyIdx)->value());

  // Connection lifespan indexed write targets downstream Connection tier.
  attempt1.setIndexedData(kConnectPortIdx, std::make_unique<SimpleIntObject>(443),
                          FilterState::LifeSpan::Connection);
  EXPECT_EQ(443, attempt1.getIndexedDataReadOnly<SimpleIntObject>(kConnectPortIdx)->value());
  EXPECT_EQ(443, downstream_fs_->parent()
                     ->parent()
                     ->getIndexedDataReadOnly<SimpleIntObject>(kConnectPortIdx)
                     ->value());

  // Attempt 2 sees Attempt 1's Request indexed write, discards Attempt 1's FilterChain indexed
  // write, commits its own FilterChain write, and writes through post-commit.
  UpstreamFilterState attempt2(downstream_fs_);
  EXPECT_EQ("ds.example.com",
            attempt2.getIndexedDataReadOnly<StringAccessor>(kServerNameIdx)->asString());
  EXPECT_EQ(10, attempt2.getIndexedDataReadOnly<SimpleIntObject>(kLocalReplyIdx)->value());
  attempt2.setIndexedData(kServerNameIdx,
                          std::make_unique<StringAccessorImpl>("attempt2.example.com"),
                          FilterState::LifeSpan::FilterChain);
  attempt2.setIndexedData(kLocalReplyIdx, std::make_unique<SimpleIntObject>(20),
                          FilterState::LifeSpan::Request);
  attempt2.commitToDownstream();
  EXPECT_EQ("attempt2.example.com",
            downstream_fs_->getIndexedDataReadOnly<StringAccessor>(kServerNameIdx)->asString());
  EXPECT_EQ(20, downstream_fs_->getIndexedDataReadOnly<SimpleIntObject>(kLocalReplyIdx)->value());

  // Post-commit write-through for indexed data (both FilterChain and Request).
  attempt2.setIndexedData(kServerNameIdx,
                          std::make_unique<StringAccessorImpl>("postcommit-fc.example.com"),
                          FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("postcommit-fc.example.com",
            downstream_fs_->getIndexedDataReadOnly<StringAccessor>(kServerNameIdx)->asString());
  attempt2.setIndexedData(kLocalReplyIdx, std::make_unique<SimpleIntObject>(30),
                          FilterState::LifeSpan::Request);
  EXPECT_EQ(30, downstream_fs_->getIndexedDataReadOnly<SimpleIntObject>(kLocalReplyIdx)->value());
  EXPECT_EQ(30, attempt2.getIndexedDataReadOnly<SimpleIntObject>(kLocalReplyIdx)->value());
}

TEST_F(UpstreamFilterStateTest, CanonicalIndexedFastPathPreservedAcrossCommitAndNullShadowing) {
  constexpr auto kIdx = FilterStateIndex::UpstreamServerName;
  downstream_fs_->setIndexedData<kIdx>(
      std::make_shared<Network::UpstreamServerName>("ds.example.com"),
      FilterState::LifeSpan::FilterChain);

  UpstreamFilterState ufs(downstream_fs_);
  // Read-through from downstream preserves canonical status.
  bool is_canonical = false;
  ASSERT_NE(nullptr, ufs.getIndexedDataReadOnlyCanonical(kIdx, is_canonical));
  EXPECT_TRUE(is_canonical);
  EXPECT_EQ("ds.example.com", ufs.getIndexedDataReadOnly<kIdx>()->value());

  // Local canonical write stays canonical pre-commit and across commitToDownstream().
  ufs.setIndexedData<kIdx>(std::make_shared<Network::UpstreamServerName>("up.example.com"),
                           FilterState::LifeSpan::FilterChain);
  is_canonical = false;
  ASSERT_NE(nullptr, ufs.getIndexedDataReadOnlyCanonical(kIdx, is_canonical));
  EXPECT_TRUE(is_canonical);
  is_canonical = false;
  ASSERT_NE(nullptr, ufs.getIndexedDataMutableCanonical(kIdx, is_canonical));
  EXPECT_TRUE(is_canonical);
  EXPECT_EQ("up.example.com", ufs.getIndexedDataReadOnly<kIdx>()->value());

  // Local nullptr canonical write shadows downstream without falling back.
  UpstreamFilterState null_ufs(downstream_fs_);
  null_ufs.setIndexedData<kIdx>(nullptr, FilterState::LifeSpan::FilterChain);
  is_canonical = true;
  EXPECT_EQ(nullptr, null_ufs.getIndexedDataReadOnlyCanonical(kIdx, is_canonical));
  EXPECT_FALSE(is_canonical);
  is_canonical = true;
  EXPECT_EQ(nullptr, null_ufs.getIndexedDataMutableCanonical(kIdx, is_canonical));
  EXPECT_FALSE(is_canonical);
  EXPECT_EQ(nullptr, null_ufs.getIndexedDataReadOnly<kIdx>());

  // Commit preserves canonical flag on downstream_fs_.
  ufs.commitToDownstream();
  is_canonical = false;
  ASSERT_NE(nullptr, downstream_fs_->getIndexedDataReadOnlyCanonical(kIdx, is_canonical));
  EXPECT_TRUE(is_canonical);
  EXPECT_EQ("up.example.com", downstream_fs_->getIndexedDataReadOnly<kIdx>()->value());

  // Post-commit canonical write also preserves canonical flag.
  ufs.setIndexedData<kIdx>(std::make_shared<Network::UpstreamServerName>("post.example.com"),
                           FilterState::LifeSpan::FilterChain);
  is_canonical = false;
  ASSERT_NE(nullptr, downstream_fs_->getIndexedDataReadOnlyCanonical(kIdx, is_canonical));
  EXPECT_TRUE(is_canonical);
  EXPECT_EQ("post.example.com", downstream_fs_->getIndexedDataReadOnly<kIdx>()->value());
}

TEST_F(UpstreamFilterStateTest, StreamSharingParameterIsIgnoredOnUpstreamFilterState) {
  downstream_fs_->setData("ds_shared", std::make_shared<SimpleIntObject>(1),
                          FilterState::LifeSpan::Request,
                          StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);

  UpstreamFilterState ufs(downstream_fs_);

  // Upstream writes ignore stream_sharing across all lifespans because upstream transport socket
  // options and connection pool keys are finalized before the upstream filter chain is created.
  ufs.setData("up_fc_shared", std::make_shared<SimpleIntObject>(10),
              FilterState::LifeSpan::FilterChain,
              StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  ufs.setData("up_req_shared", std::make_shared<SimpleIntObject>(20),
              FilterState::LifeSpan::Request,
              StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  ufs.setData("up_conn_shared", std::make_shared<SimpleIntObject>(30),
              FilterState::LifeSpan::Connection,
              StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  ufs.setIndexedData(FilterStateIndex::UpstreamServerName,
                     std::make_shared<StringAccessorImpl>("up.example.com"),
                     FilterState::LifeSpan::FilterChain,
                     StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);

  auto shared_objects = ufs.objectsSharedWithUpstreamConnection();
  ASSERT_EQ(1u, shared_objects->size());
  EXPECT_EQ("ds_shared", (*shared_objects)[0].name_);

  ufs.commitToDownstream();
  auto ds_shared_after_commit = downstream_fs_->objectsSharedWithUpstreamConnection();
  ASSERT_EQ(1u, ds_shared_after_commit->size());
  EXPECT_EQ("ds_shared", (*ds_shared_after_commit)[0].name_);
}

TEST_F(UpstreamFilterStateTest, CrossTierLifeSpanCollisionsTriggerEnvoyBug) {
  // 1. Local FilterChain <-> Request collisions on UpstreamFilterState.
  {
    UpstreamFilterState ufs(downstream_fs_);
    ufs.setData("local_key", std::make_unique<SimpleIntObject>(1),
                FilterState::LifeSpan::FilterChain);
    EXPECT_ENVOY_BUG(ufs.setData("local_key", std::make_unique<SimpleIntObject>(2),
                                 FilterState::LifeSpan::Request),
                     "FilterStateAccessViolation");
  }
  {
    UpstreamFilterState ufs(downstream_fs_);
    ufs.setData("local_req", std::make_unique<SimpleIntObject>(1), FilterState::LifeSpan::Request);
    EXPECT_ENVOY_BUG(ufs.setData("local_req", std::make_unique<SimpleIntObject>(2),
                                 FilterState::LifeSpan::FilterChain),
                     "FilterStateAccessViolation");
  }

  // 2. Local FilterChain/Request followed by Connection write on UpstreamFilterState (named and
  // indexed).
  {
    UpstreamFilterState ufs(downstream_fs_);
    ufs.setData("fc_then_conn", std::make_unique<SimpleIntObject>(1),
                FilterState::LifeSpan::FilterChain);
    EXPECT_ENVOY_BUG(ufs.setData("fc_then_conn", std::make_unique<SimpleIntObject>(2),
                                 FilterState::LifeSpan::Connection),
                     "FilterStateAccessViolation");

    ufs.setIndexedData(FilterStateIndex::UpstreamServerName, std::make_unique<SimpleIntObject>(1),
                       FilterState::LifeSpan::Request);
    EXPECT_ENVOY_BUG(ufs.setIndexedData(FilterStateIndex::UpstreamServerName,
                                        std::make_unique<SimpleIntObject>(2),
                                        FilterState::LifeSpan::Connection),
                     "FilterStateAccessViolation");
  }

  // 3. Downstream Request/Connection entry collided by upstream FilterChain write immediately via
  // shared parent, and late downstream Request collision caught at commit time without divergence.
  {
    auto ds = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::FilterChain);
    ds->setData("ds_req_key", std::make_unique<SimpleIntObject>(1), FilterState::LifeSpan::Request);
    UpstreamFilterState ufs(ds);
    EXPECT_ENVOY_BUG(ufs.setData("ds_req_key", std::make_unique<SimpleIntObject>(2),
                                 FilterState::LifeSpan::FilterChain),
                     "FilterStateAccessViolation");
    EXPECT_EQ(1, ufs.getDataReadOnly<SimpleIntObject>("ds_req_key")->value());
  }
  {
    auto ds = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::FilterChain);
    UpstreamFilterState ufs(ds);
    ufs.setData("late_conflict_key", std::make_unique<SimpleIntObject>(2),
                FilterState::LifeSpan::FilterChain);
    ds->setData("late_conflict_key", std::make_unique<SimpleIntObject>(1),
                FilterState::LifeSpan::Request);
    EXPECT_ENVOY_BUG(ufs.commitToDownstream(), "FilterStateAccessViolation");
    EXPECT_EQ(1, ds->getDataReadOnly<SimpleIntObject>("late_conflict_key")->value());
#if defined(NDEBUG) || defined(ENVOY_CONFIG_COVERAGE)
    EXPECT_EQ(1, ufs.getDataReadOnly<SimpleIntObject>("late_conflict_key")->value());
#endif
  }
  {
    auto ds = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::FilterChain);
    ds->setIndexedData(FilterStateIndex::LocalReplyOwner, std::make_unique<SimpleIntObject>(1),
                       FilterState::LifeSpan::Connection);
    UpstreamFilterState ufs(ds);
    EXPECT_ENVOY_BUG(ufs.setIndexedData(FilterStateIndex::LocalReplyOwner,
                                        std::make_unique<SimpleIntObject>(2),
                                        FilterState::LifeSpan::Request),
                     "FilterStateAccessViolation");
    EXPECT_EQ(
        1, ufs.getIndexedDataReadOnly<SimpleIntObject>(FilterStateIndex::LocalReplyOwner)->value());
    ufs.commitToDownstream();
    EXPECT_ENVOY_BUG(ufs.setIndexedData(FilterStateIndex::LocalReplyOwner,
                                        std::make_unique<SimpleIntObject>(2),
                                        FilterState::LifeSpan::FilterChain),
                     "FilterStateAccessViolation");
  }
  {
    // Cross-attempt Request -> FilterChain collision via shared downstream Request tier.
    auto ds = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::FilterChain);
    UpstreamFilterState attempt1(ds);
    attempt1.setData("cross_attempt_req", std::make_unique<SimpleIntObject>(1),
                     FilterState::LifeSpan::Request);
    UpstreamFilterState attempt2(ds);
    EXPECT_ENVOY_BUG(attempt2.setData("cross_attempt_req", std::make_unique<SimpleIntObject>(2),
                                      FilterState::LifeSpan::FilterChain),
                     "FilterStateAccessViolation");
  }
}

// Guards against post-commit FilterChain writes diverging when downstream_filter_state_ rejects a
// lifespan collision (detectable in NDEBUG builds where IS_ENVOY_BUG continues in-process).
TEST_F(UpstreamFilterStateTest, PostCommitFilterChainCollisionDoesNotDivergeLocalState) {
  downstream_fs_->setData("ds_req_key", std::make_unique<SimpleIntObject>(1),
                          FilterState::LifeSpan::Request);
  downstream_fs_->setIndexedData(FilterStateIndex::LocalReplyOwner,
                                 std::make_unique<SimpleIntObject>(1),
                                 FilterState::LifeSpan::Connection);

  UpstreamFilterState ufs(downstream_fs_);
  ufs.commitToDownstream();

  EXPECT_ENVOY_BUG(ufs.setData("ds_req_key", std::make_unique<SimpleIntObject>(2),
                               FilterState::LifeSpan::FilterChain),
                   "FilterStateAccessViolation");
  EXPECT_EQ(1, downstream_fs_->getDataReadOnly<SimpleIntObject>("ds_req_key")->value());
  EXPECT_EQ(1, ufs.getDataReadOnly<SimpleIntObject>("ds_req_key")->value());

  Assert::resetEnvoyBugCountersForTest();
  EXPECT_ENVOY_BUG(ufs.setIndexedData(FilterStateIndex::LocalReplyOwner,
                                      std::make_unique<SimpleIntObject>(2),
                                      FilterState::LifeSpan::FilterChain),
                   "FilterStateAccessViolation");
  EXPECT_EQ(
      1, downstream_fs_->getIndexedDataReadOnly<SimpleIntObject>(FilterStateIndex::LocalReplyOwner)
             ->value());
  EXPECT_EQ(
      1, ufs.getIndexedDataReadOnly<SimpleIntObject>(FilterStateIndex::LocalReplyOwner)->value());
}

// Guards against Request writes bypassing downstream FilterChain or Connection collision checks
// (which would happen if Request writes went directly into parent_ instead of downstream_fs_).
TEST_F(UpstreamFilterStateTest,
       RequestCollisionWithDownstreamFilterChainOrConnectionTriggersEnvoyBug) {
  auto fc_obj = std::make_shared<SimpleIntObject>(10);
  auto conn_obj = std::make_shared<SimpleIntObject>(20);
  downstream_fs_->setData("ds_fc_key", fc_obj, FilterState::LifeSpan::FilterChain);
  downstream_fs_->setData("ds_conn_key", conn_obj, FilterState::LifeSpan::Connection);

  UpstreamFilterState attempt1(downstream_fs_);

  EXPECT_ENVOY_BUG(attempt1.setData("ds_fc_key", fc_obj, FilterState::LifeSpan::Request),
                   "FilterStateAccessViolation");
  EXPECT_FALSE(downstream_fs_->parent()->hasDataWithName("ds_fc_key"));

  Assert::resetEnvoyBugCountersForTest();
  EXPECT_ENVOY_BUG(attempt1.setData("ds_conn_key", conn_obj, FilterState::LifeSpan::Request),
                   "FilterStateAccessViolation");

  // A subsequent retry attempt can still legitimately update the FilterChain key.
  UpstreamFilterState attempt2(downstream_fs_);
  attempt2.setData("ds_fc_key", std::make_shared<SimpleIntObject>(11),
                   FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(11, attempt2.getDataReadOnly<SimpleIntObject>("ds_fc_key")->value());
}

// Guards against concurrent hedged attempts bypassing the local FilterChain collision check when
// another attempt has already written the same key at LifeSpan::Request.
TEST_F(UpstreamFilterStateTest, HedgedAttemptRequestCollisionDoesNotMutateDownstream) {
  UpstreamFilterState attempt1(downstream_fs_);
  UpstreamFilterState attempt2(downstream_fs_);

  attempt1.setData("hedged_key", std::make_shared<SimpleIntObject>(1),
                   FilterState::LifeSpan::FilterChain);
  attempt2.setData("hedged_key", std::make_shared<SimpleIntObject>(2),
                   FilterState::LifeSpan::Request);

  EXPECT_ENVOY_BUG(attempt1.setData("hedged_key", std::make_shared<SimpleIntObject>(3),
                                    FilterState::LifeSpan::Request),
                   "FilterStateAccessViolation");
  EXPECT_EQ(2, downstream_fs_->getDataReadOnly<SimpleIntObject>("hedged_key")->value());
  EXPECT_EQ(2, attempt2.getDataReadOnly<SimpleIntObject>("hedged_key")->value());
  EXPECT_EQ(1, attempt1.getDataReadOnly<SimpleIntObject>("hedged_key")->value());
}

TEST_F(UpstreamFilterStateTest, ClearDataAndClearIndexedData) {
  constexpr auto kIdx = FilterStateIndex::UpstreamServerName;
  downstream_fs_->setData("ds_fc", std::make_shared<StringAccessorImpl>("from_ds_fc"),
                          FilterState::LifeSpan::FilterChain);
  downstream_fs_->setData("ds_req", std::make_shared<StringAccessorImpl>("from_ds_req"),
                          FilterState::LifeSpan::Request);
  downstream_fs_->setIndexedData(kIdx, std::make_shared<StringAccessorImpl>("ds.example.com"),
                                 FilterState::LifeSpan::FilterChain);

  UpstreamFilterState ufs(downstream_fs_);
  ufs.setData("ds_fc", std::make_shared<StringAccessorImpl>("from_local"),
              FilterState::LifeSpan::FilterChain);
  ufs.setData("local_only", std::make_shared<StringAccessorImpl>("temp"),
              FilterState::LifeSpan::FilterChain);
  ufs.setIndexedData(kIdx, std::make_shared<StringAccessorImpl>("local.example.com"),
                     FilterState::LifeSpan::FilterChain);

  // Pre-commit FilterChain clears remove attempt-local state without mutating downstream.
  ufs.clearData("ds_fc", FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("from_ds_fc", ufs.getDataReadOnly<StringAccessor>("ds_fc")->asString());
  EXPECT_EQ("from_ds_fc", downstream_fs_->getDataReadOnly<StringAccessor>("ds_fc")->asString());

  ufs.clearData("local_only", FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(ufs.hasDataWithName("local_only"));

  ufs.clearIndexedData(kIdx, FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("ds.example.com", ufs.getIndexedDataReadOnly<StringAccessor>(kIdx)->asString());
  EXPECT_EQ("ds.example.com",
            downstream_fs_->getIndexedDataReadOnly<StringAccessor>(kIdx)->asString());

  // Pre-commit Request clear delegates directly to downstream_fs_ without touching local data.
  ufs.clearData("ds_req", FilterState::LifeSpan::Request);
  EXPECT_FALSE(ufs.hasDataWithName("ds_req"));
  EXPECT_FALSE(downstream_fs_->hasDataWithName("ds_req"));

  // Post-commit FilterChain clears delegate directly to downstream_fs_.
  ufs.commitToDownstream();
  ufs.clearData("ds_fc", FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(downstream_fs_->hasDataWithName("ds_fc"));
  ufs.clearIndexedData(kIdx, FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(downstream_fs_->hasIndexedData(kIdx));
}

} // namespace
} // namespace Router
} // namespace Envoy
