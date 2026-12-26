#pragma once

#include <cstdint>
#include <string>

#include "envoy/http/header_map.h"
#include "envoy/network/listen_socket.h"
#include "envoy/runtime/extensible_runtime.h"
#include "envoy/runtime/runtime.h"
#include "envoy/type/v3/percent.pb.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/callback_impl.h"

#include "test/mocks/stats/mocks.h"

#include "absl/container/node_hash_map.h"
#include "absl/strings/string_view.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Runtime {

class MockSnapshot : public Snapshot {
public:
  MockSnapshot();
  ~MockSnapshot() override;

  // Provide a default implementation of mocked featureEnabled/2.
  bool featureEnabledDefault(absl::string_view, uint64_t default_value) {
    if (default_value == 0) {
      return false;
    } else if (default_value == 100) {
      return true;
    } else {
      PANIC("Not implemented yet. You may want to set expectation of mocked"
            "featureEnabled() instead.");
    }
  }

  MOCK_METHOD(bool, deprecatedFeatureEnabled, (absl::string_view key, bool default_enabled),
              (const));
  MOCK_METHOD(bool, runtimeFeatureEnabled, (absl::string_view key), (const));
  MOCK_METHOD(bool, featureEnabled, (absl::string_view key, uint64_t default_value), (const));
  MOCK_METHOD(bool, featureEnabled,
              (absl::string_view key, uint64_t default_value, uint64_t random_value), (const));
  MOCK_METHOD(bool, featureEnabled,
              (absl::string_view key, uint64_t default_value, uint64_t random_value,
               uint64_t num_buckets),
              (const));
  MOCK_METHOD(bool, featureEnabled,
              (absl::string_view key, const envoy::type::v3::FractionalPercent& default_value),
              (const));
  MOCK_METHOD(bool, featureEnabled,
              (absl::string_view key, const envoy::type::v3::FractionalPercent& default_value,
               uint64_t random_value),
              (const));
  MOCK_METHOD(ConstStringOptRef, get, (absl::string_view key), (const));
  MOCK_METHOD(uint64_t, getInteger, (absl::string_view key, uint64_t default_value), (const));
  MOCK_METHOD(double, getDouble, (absl::string_view key, double default_value), (const));
  MOCK_METHOD(bool, getBoolean, (absl::string_view key, bool default_value), (const));
  MOCK_METHOD(const std::vector<OverrideLayerConstPtr>&, getLayers, (), (const));
};

class MockLoader : public Loader {
public:
  MockLoader();
  ~MockLoader() override;

  MOCK_METHOD(absl::Status, initialize, (Upstream::ClusterManager & cm));
  MOCK_METHOD(absl::Status, onWorkerThreadsRegistered, ());
  MOCK_METHOD(const Snapshot&, snapshot, (), (const));
  MOCK_METHOD(SnapshotConstSharedPtr, threadsafeSnapshot, ());
  MOCK_METHOD(absl::Status, mergeValues, ((const absl::node_hash_map<std::string, std::string>&)));
  MOCK_METHOD(void, startRtdsSubscriptions, (ReadyCallback));
  MOCK_METHOD(Stats::Scope&, getRootScope, ());
  MOCK_METHOD(void, countDeprecatedFeatureUse, (), (const));
  MOCK_METHOD(Common::CallbackHandlePtr, addUpdateCallback, (UpdateCallback));

  SnapshotConstSharedPtr threadsafe_snapshot_{
      std::make_shared<const testing::NiceMock<MockSnapshot>>()};
  testing::NiceMock<MockSnapshot> snapshot_;
  testing::NiceMock<Stats::MockStore> store_;
  // Backs the default addUpdateCallback() action. Run its callbacks to simulate a new snapshot.
  Common::CallbackManager<void> update_callbacks_;
};

class MockOverrideLayer : public Snapshot::OverrideLayer {
public:
  MockOverrideLayer();
  ~MockOverrideLayer() override;

  MOCK_METHOD(const std::string&, name, (), (const));
  MOCK_METHOD(const Snapshot::EntryMap&, values, (), (const));
};

} // namespace Runtime

namespace ExtensibleRuntime {

class MockProvider : public Provider {
public:
  MockProvider();
  ~MockProvider() override;

  MOCK_METHOD(bool, runtimeFeatureEnabled, (absl::string_view feature), (const, override));
  MOCK_METHOD(bool, connectionRuntimeFeatureEnabled,
              (absl::string_view feature, const StreamInfo::StreamInfo& stream_info),
              (const, override));
  MOCK_METHOD(bool, requestRuntimeFeatureEnabled,
              (absl::string_view feature, const StreamInfo::StreamInfo& stream_info),
              (const, override));
  MOCK_METHOD(void, onConnectionAccepted,
              (const Network::ConnectionSocket& socket, StreamInfo::StreamInfo& stream_info),
              (const, override));
  MOCK_METHOD(void, onRequestHeaders,
              (const Http::RequestHeaderMap& request_headers, StreamInfo::StreamInfo& stream_info),
              (const, override));
};

class MockProviderFactory : public ProviderFactory {
public:
  MockProviderFactory();
  ~MockProviderFactory() override;

  MOCK_METHOD(ProviderPtr, createProvider, (const Protobuf::Message& config), (override));
  MOCK_METHOD(ProtobufTypes::MessagePtr, createEmptyConfigProto, (), (override));
  MOCK_METHOD(std::string, name, (), (const, override));
};

} // namespace ExtensibleRuntime
} // namespace Envoy
