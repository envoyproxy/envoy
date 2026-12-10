#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/config/decoded_resource_cache.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/config/mocks.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;

namespace Envoy {
namespace Config {
namespace {

Protobuf::Any clusterAny(const std::string& name, uint32_t connect_timeout_s) {
  envoy::config::cluster::v3::Cluster cluster;
  cluster.set_name(name);
  cluster.mutable_connect_timeout()->set_seconds(connect_timeout_s);
  Protobuf::Any any;
  EXPECT_TRUE(any.PackFrom(cluster));
  return any;
}

Protobuf::Any wrapperAny(const envoy::service::discovery::v3::Resource& wrapper) {
  Protobuf::Any any;
  EXPECT_TRUE(any.PackFrom(wrapper));
  return any;
}

class DecodedResourceCacheTest : public testing::Test {
protected:
  using MockDecoder = testing::NiceMock<MockOpaqueResourceDecoder>;

  DecodedResourceCacheTest() : decoder_(makeDecoder()) {}

  // A decoder that unpacks a Cluster and counts its decodes.
  std::shared_ptr<MockDecoder> makeDecoder() {
    auto decoder = std::make_shared<MockDecoder>();
    ON_CALL(*decoder, decodeResource(_, _))
        .WillByDefault(Invoke([this](const Protobuf::Any& any, Protobuf::Arena& arena)
                                  -> Protobuf::Arena::UniquePtr<Protobuf::Message> {
          ++decodes_;
          auto cluster = Protobuf::Arena::MakeUnique<envoy::config::cluster::v3::Cluster>(&arena);
          // A heartbeat has no resource to unpack.
          if (!any.type_url().empty()) {
            EXPECT_TRUE(any.UnpackTo(cluster.get()));
          }
          return cluster;
        }));
    ON_CALL(*decoder, resourceName(_)).WillByDefault(Invoke([](const Protobuf::Message& m) {
      return dynamic_cast<const envoy::config::cluster::v3::Cluster&>(m).name();
    }));
    return decoder;
  }

  DecodedResourcePtr decode(const Protobuf::Any& any, const std::string& version) {
    return std::move(cache_.decode(decoder_, any, version, arena_).value());
  }

  uint64_t hits() { return store_.counter("control_plane.resource_reuse_hit").value(); }
  uint64_t misses() { return store_.counter("control_plane.resource_reuse_miss").value(); }

  Stats::TestUtil::TestStore store_;
  const DecodedResourceCacheStats stats_{DecodedResourceCache::generateStats(*store_.rootScope())};
  int decodes_{};
  std::shared_ptr<MockDecoder> decoder_;
  Protobuf::Arena arena_;
  DecodedResourceCache cache_{&stats_};
};

TEST_F(DecodedResourceCacheTest, UnchangedBytesAreNotDecodedAgain) {
  EXPECT_EQ("a", decode(clusterAny("a", 1), "v1")->name());
  cache_.endUpdate();
  EXPECT_EQ(1, decodes_);

  DecodedResourcePtr again = decode(clusterAny("a", 1), "v2");
  cache_.endUpdate();
  EXPECT_EQ(1, decodes_);
  EXPECT_EQ(1, hits());
  EXPECT_EQ("a", again->name());
  // The update's version, not the version the bytes were first decoded in.
  EXPECT_EQ("v2", again->version());
  EXPECT_EQ(1, dynamic_cast<const envoy::config::cluster::v3::Cluster&>(again->resource())
                   .connect_timeout()
                   .seconds());
}

TEST_F(DecodedResourceCacheTest, NonDeterministicDecoderIsNeverReused) {
  ON_CALL(*decoder_, isDeterministic()).WillByDefault(Return(false));
  decode(clusterAny("a", 1), "v1");
  cache_.endUpdate();
  decode(clusterAny("a", 1), "v2");
  cache_.endUpdate();
  EXPECT_EQ(2, decodes_);
  EXPECT_EQ(0, hits());
}

TEST_F(DecodedResourceCacheTest, ChangedBytesAreDecoded) {
  decode(clusterAny("a", 1), "v1");
  cache_.endUpdate();
  DecodedResourcePtr changed = decode(clusterAny("a", 2), "v2");
  cache_.endUpdate();
  EXPECT_EQ(2, decodes_);
  EXPECT_EQ(2, dynamic_cast<const envoy::config::cluster::v3::Cluster&>(changed->resource())
                   .connect_timeout()
                   .seconds());
}

TEST_F(DecodedResourceCacheTest, ResourcesMissingFromAnUpdateAreForgotten) {
  decode(clusterAny("a", 1), "v1");
  decode(clusterAny("b", 1), "v1");
  cache_.endUpdate();
  decode(clusterAny("a", 1), "v2"); // b is not in this update.
  cache_.endUpdate();
  decode(clusterAny("b", 1), "v3");
  cache_.endUpdate();
  EXPECT_EQ(3, decodes_);
}

TEST_F(DecodedResourceCacheTest, AbortedUpdateKeepsThePreviousReference) {
  decode(clusterAny("a", 1), "v1");
  cache_.endUpdate();
  decode(clusterAny("c", 1), "v2");
  cache_.abortUpdate();
  // "a" is still reusable after the aborted update.
  decode(clusterAny("a", 1), "v3");
  cache_.endUpdate();
  EXPECT_EQ(2, decodes_);
  // A resource first seen in the aborted update was not kept.
  decode(clusterAny("c", 1), "v4");
  cache_.endUpdate();
  EXPECT_EQ(3, decodes_);
}

TEST_F(DecodedResourceCacheTest, WrappedResourceReportsTheCurrentUpdateVersion) {
  envoy::config::cluster::v3::Cluster cluster;
  cluster.set_name("a");
  envoy::service::discovery::v3::Resource wrapper;
  wrapper.set_name("a");
  wrapper.set_version("own");
  EXPECT_TRUE(wrapper.mutable_resource()->PackFrom(cluster));
  Protobuf::Any any;
  ASSERT_TRUE(any.PackFrom(wrapper));

  EXPECT_EQ("v1", decode(any, "v1")->version());
  cache_.endUpdate();
  DecodedResourcePtr again = decode(any, "v2");
  EXPECT_EQ(1, hits());
  EXPECT_EQ("v2", again->version());
}

TEST_F(DecodedResourceCacheTest, ReusedResourceOutlivesTheArenaItWasDecodedOn) {
  DecodedResourcePtr reused;
  {
    Protobuf::Arena first_arena;
    ASSERT_TRUE(cache_.decode(decoder_, clusterAny("a", 7), "v1", first_arena).ok());
    cache_.endUpdate();
  }
  reused = decode(clusterAny("a", 7), "v2");
  EXPECT_EQ(7, dynamic_cast<const envoy::config::cluster::v3::Cluster&>(reused->resource())
                   .connect_timeout()
                   .seconds());
}

TEST_F(DecodedResourceCacheTest, MissesAndHitsAreCounted) {
  decode(clusterAny("a", 1), "v1");
  decode(clusterAny("b", 1), "v1");
  cache_.endUpdate();
  decode(clusterAny("a", 1), "v2");
  decode(clusterAny("b", 2), "v2");
  cache_.endUpdate();
  EXPECT_EQ(1, hits());
  EXPECT_EQ(3, store_.counter("control_plane.resource_reuse_miss").value());
}

// Decoders may validate differently, so a decode by another decoder is not reused.
TEST_F(DecodedResourceCacheTest, AnotherDecoderDecodesAgain) {
  decode(clusterAny("a", 1), "v1");
  cache_.endUpdate();
  decoder_ = makeDecoder();
  decode(clusterAny("a", 1), "v2");
  EXPECT_EQ(2, decodes_);
  EXPECT_EQ(0, hits());
}

TEST_F(DecodedResourceCacheTest, ClearForgetsEveryDecode) {
  decode(clusterAny("a", 1), "v1");
  cache_.endUpdate();
  cache_.clear();
  decode(clusterAny("a", 1), "v2");
  EXPECT_EQ(2, decodes_);
}

TEST_F(DecodedResourceCacheTest, SameBytesTwiceInOneUpdateAreDecodedOnce) {
  DecodedResourcePtr first = decode(clusterAny("a", 1), "v1");
  DecodedResourcePtr second = decode(clusterAny("a", 1), "v1");
  EXPECT_EQ(1, decodes_);
  EXPECT_EQ(1, hits());
  EXPECT_EQ(1, misses());
  EXPECT_EQ("a", second->name());
  EXPECT_EQ(&first->resource(), &second->resource());
}

// A heartbeat carries no resource, so nothing is kept or counted.
TEST_F(DecodedResourceCacheTest, HeartbeatIsNotKept) {
  envoy::service::discovery::v3::Resource heartbeat;
  heartbeat.set_name("a");
  heartbeat.mutable_ttl()->set_seconds(1);
  const Protobuf::Any any = wrapperAny(heartbeat);

  EXPECT_FALSE(decode(any, "v1")->hasResource());
  cache_.endUpdate();
  EXPECT_FALSE(decode(any, "v2")->hasResource());
  EXPECT_EQ(0, hits());
  EXPECT_EQ(0, misses());
}

TEST_F(DecodedResourceCacheTest, FailedDecodeIsNotCounted) {
  Protobuf::Any bad;
  bad.set_type_url("type.googleapis.com/envoy.service.discovery.v3.Resource");
  bad.set_value("not a proto");
  EXPECT_FALSE(cache_.decode(decoder_, bad, "v1", arena_).ok());
  EXPECT_EQ(0, hits());
  EXPECT_EQ(0, misses());
}

// A reused wrapped resource keeps its name, aliases, TTL and metadata.
TEST_F(DecodedResourceCacheTest, ReusedWrapperKeepsAliasesTtlAndMetadata) {
  envoy::config::cluster::v3::Cluster cluster;
  cluster.set_name("a");
  envoy::service::discovery::v3::Resource wrapper;
  wrapper.set_name("a");
  wrapper.add_aliases("alias");
  wrapper.mutable_ttl()->set_seconds(5);
  (*wrapper.mutable_metadata()->mutable_filter_metadata())["ns"] = Protobuf::Struct();
  EXPECT_TRUE(wrapper.mutable_resource()->PackFrom(cluster));
  const Protobuf::Any any = wrapperAny(wrapper);

  decode(any, "v1");
  cache_.endUpdate();
  DecodedResourcePtr again = decode(any, "v2");
  EXPECT_EQ(1, hits());
  EXPECT_EQ("a", again->name());
  EXPECT_THAT(again->aliases(), testing::ElementsAre("alias"));
  EXPECT_EQ(std::chrono::milliseconds(5000), again->ttl());
  ASSERT_TRUE(again->metadata().has_value());
  EXPECT_TRUE(again->metadata()->filter_metadata().contains("ns"));
}

// Type URL "T" with value "\0V" and type URL "T\0" with value "V" are different resources.
TEST_F(DecodedResourceCacheTest, KeyKeepsTypeUrlAndValueApart) {
  ON_CALL(*decoder_, decodeResource(_, _))
      .WillByDefault(
          Invoke([this](const Protobuf::Any& any,
                        Protobuf::Arena& arena) -> Protobuf::Arena::UniquePtr<Protobuf::Message> {
            ++decodes_;
            auto cluster = Protobuf::Arena::MakeUnique<envoy::config::cluster::v3::Cluster>(&arena);
            cluster->set_name(any.type_url());
            return cluster;
          }));
  const std::string nul(1, '\0');
  Protobuf::Any first;
  first.set_type_url("T");
  first.set_value(nul + "V");
  Protobuf::Any second;
  second.set_type_url("T" + nul);
  second.set_value("V");

  decode(first, "v1");
  cache_.endUpdate();
  EXPECT_EQ("T" + nul, decode(second, "v2")->name());
  EXPECT_EQ(2, decodes_);
  EXPECT_EQ(0, hits());
}

} // namespace
} // namespace Config
} // namespace Envoy
