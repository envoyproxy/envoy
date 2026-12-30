#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

#include "envoy/registry/registry.h"

#include "source/common/http/message_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/io_socket_error_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/filters/listener/dynamic_modules/filter.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/io_handle.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/tracing/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"

#include "absl/synchronization/mutex.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace ListenerFilters {

// ObjectFactory used by the typed filter-state tests: the module writes through this factory via
// envoy_dynamic_module_callback_listener_filter_set_filter_state_typed. It returns nullptr for
// "BAD_VALUE" to exercise the factory-failure branch.
class ListenerTestTypedObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.listener_set_typed_object"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    if (data == "BAD_VALUE") {
      return nullptr;
    }
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};

REGISTER_FACTORY(ListenerTestTypedObjectFactory, StreamInfo::FilterState::ObjectFactory);

// A second typed object factory under a distinct name, so a test can store two filter-state values
// and verify that consecutive getter calls do not invalidate each other.
class ListenerSecondTestTypedObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.listener_set_typed_object_second"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};

REGISTER_FACTORY(ListenerSecondTestTypedObjectFactory, StreamInfo::FilterState::ObjectFactory);

#ifdef SOL_IP
// Helper action to set sockaddr in arg2 for getSocketOption mocking.
ACTION_P(SetArg2Sockaddr, val) {
  const sockaddr_in& sin = reinterpret_cast<const sockaddr_in&>(val);
  (static_cast<sockaddr_in*>(arg2))->sin_addr = sin.sin_addr;
  (static_cast<sockaddr_in*>(arg2))->sin_family = sin.sin_family;
  (static_cast<sockaddr_in*>(arg2))->sin_port = sin.sin_port;
}
#endif // SOL_IP

// A simple mock implementation of ListenerFilterBuffer for testing.
class MockListenerFilterBuffer : public Network::ListenerFilterBuffer {
public:
  MockListenerFilterBuffer(Buffer::Instance& buffer) : buffer_(buffer) {}

  const Buffer::ConstRawSlice rawSlice() const override {
    Buffer::RawSliceVector slices = buffer_.getRawSlices();
    if (slices.empty()) {
      return {nullptr, 0};
    }
    return {slices[0].mem_, slices[0].len_};
  }

  bool drain(uint64_t length) override {
    if (length > buffer_.length()) {
      length = buffer_.length();
    }
    buffer_.drain(length);
    return true;
  }

private:
  Buffer::Instance& buffer_;
};

class DynamicModuleListenerFilterAbiCallbackTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("listener_no_op", "c"), false);
    EXPECT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    EXPECT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
    // Re-open stat creation so tests can call `define_*` from the test thread.
    filter_config_->stat_creation_frozen_ = false;

    ON_CALL(callbacks_, dispatcher()).WillByDefault(testing::ReturnRef(worker_thread_dispatcher_));
    ON_CALL(callbacks_, filterState()).WillByDefault([this]() -> StreamInfo::FilterState& {
      return *callbacks_.stream_info_.filterState();
    });

    filter_ = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
    filter_->onAccept(callbacks_);
  }

  void TearDown() override { filter_.reset(); }

  void* filterPtr() { return static_cast<void*>(filter_.get()); }

  void expectDynamicMetadata(envoy::config::core::v3::Metadata& metadata) {
    EXPECT_CALL(callbacks_, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
    EXPECT_CALL(callbacks_.stream_info_, dynamicMetadata())
        .WillRepeatedly(testing::ReturnRef(metadata));
  }

  // Gives the socket a remote address, and makes a continue move the socket out to the new
  // connection as `ActiveTcpSocket` does, where `socket()` then has nothing to return. A call
  // to `socket()` after the continue fails the test.
  void modelSocketMovedByContinue() {
    auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
    callbacks_.socket_.connection_info_provider_ =
        std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
    ON_CALL(callbacks_, continueFilterChain(_)).WillByDefault([this](bool) {
      socket_moved_ = true;
    });
    ON_CALL(callbacks_, socket()).WillByDefault([this]() -> Network::ConnectionSocket& {
      EXPECT_FALSE(socket_moved_) << "the socket was used after the continue moved it";
      return callbacks_.socket_;
    });
  }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  DynamicModuleListenerFilterConfigSharedPtr filter_config_;
  std::shared_ptr<DynamicModuleListenerFilter> filter_;
  NiceMock<Network::MockListenerFilterCallbacks> callbacks_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<Event::MockDispatcher> worker_thread_dispatcher_{"worker_0"};
  bool socket_moved_ = false;
};

// =============================================================================
// Tests for get_buffer_chunk.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetBufferChunkWithData) {
  Buffer::OwnedImpl buffer("hello world");
  MockListenerFilterBuffer mock_buffer(buffer);
  filter_->setCurrentBufferForTest(&mock_buffer);

  envoy_dynamic_module_type_envoy_buffer chunk = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_buffer_chunk(filterPtr(), &chunk);

  EXPECT_TRUE(ok);
  EXPECT_NE(nullptr, chunk.ptr);
  EXPECT_EQ(11, chunk.length);
  EXPECT_EQ("hello world", std::string(chunk.ptr, chunk.length));

  filter_->setCurrentBufferForTest(nullptr);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetBufferChunkNullBuffer) {
  envoy_dynamic_module_type_envoy_buffer chunk = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_buffer_chunk(filterPtr(), &chunk);

  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, chunk.ptr);
  EXPECT_EQ(0, chunk.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetBufferChunkEmptyBuffer) {
  Buffer::OwnedImpl empty_buffer;
  MockListenerFilterBuffer mock_buffer(empty_buffer);
  filter_->setCurrentBufferForTest(&mock_buffer);

  envoy_dynamic_module_type_envoy_buffer chunk = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_buffer_chunk(filterPtr(), &chunk);

  EXPECT_TRUE(ok);
  EXPECT_EQ(0, chunk.length);

  filter_->setCurrentBufferForTest(nullptr);
}

// =============================================================================
// Tests for drain_buffer.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, DrainBufferWithData) {
  Buffer::OwnedImpl buffer("hello world");
  MockListenerFilterBuffer mock_buffer(buffer);
  filter_->setCurrentBufferForTest(&mock_buffer);

  bool ok = envoy_dynamic_module_callback_listener_filter_drain_buffer(filterPtr(), 6);
  EXPECT_TRUE(ok);
  EXPECT_EQ("world", buffer.toString());

  filter_->setCurrentBufferForTest(nullptr);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, DrainBufferNullBuffer) {
  bool ok = envoy_dynamic_module_callback_listener_filter_drain_buffer(filterPtr(), 10);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, DrainBufferZeroLength) {
  Buffer::OwnedImpl buffer("test");
  MockListenerFilterBuffer mock_buffer(buffer);
  filter_->setCurrentBufferForTest(&mock_buffer);

  bool ok = envoy_dynamic_module_callback_listener_filter_drain_buffer(filterPtr(), 0);
  EXPECT_FALSE(ok);
  EXPECT_EQ("test", buffer.toString());

  filter_->setCurrentBufferForTest(nullptr);
}

// =============================================================================
// Tests for set_detected_transport_protocol.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDetectedTransportProtocol) {
  EXPECT_CALL(callbacks_.socket_, setDetectedTransportProtocol(absl::string_view("tls")));

  char protocol[] = "tls";
  envoy_dynamic_module_type_module_buffer protocol_buf = {protocol, 3};
  envoy_dynamic_module_callback_listener_filter_set_detected_transport_protocol(filterPtr(),
                                                                                protocol_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDetectedTransportProtocolNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);
  // Callbacks not set.

  char protocol[] = "tls";
  envoy_dynamic_module_type_module_buffer protocol_buf = {protocol, 3};
  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_set_detected_transport_protocol(
      static_cast<void*>(filter.get()), protocol_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDetectedTransportProtocolNullProtocol) {
  // Should not crash with null protocol.
  envoy_dynamic_module_type_module_buffer protocol_buf = {nullptr, 3};
  envoy_dynamic_module_callback_listener_filter_set_detected_transport_protocol(filterPtr(),
                                                                                protocol_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDetectedTransportProtocolZeroLength) {
  char protocol[] = "tls";
  envoy_dynamic_module_type_module_buffer protocol_buf = {protocol, 0};
  // Should not call socket method with zero length.
  envoy_dynamic_module_callback_listener_filter_set_detected_transport_protocol(filterPtr(),
                                                                                protocol_buf);
}

// =============================================================================
// Tests for set_requested_server_name.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRequestedServerName) {
  EXPECT_CALL(callbacks_.socket_, setRequestedServerName(absl::string_view("example.com")));

  char name[] = "example.com";
  envoy_dynamic_module_type_module_buffer name_buf = {name, 11};
  envoy_dynamic_module_callback_listener_filter_set_requested_server_name(filterPtr(), name_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRequestedServerNameNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char name[] = "example.com";
  envoy_dynamic_module_type_module_buffer name_buf = {name, 11};
  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_set_requested_server_name(
      static_cast<void*>(filter.get()), name_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRequestedServerNameNullName) {
  envoy_dynamic_module_type_module_buffer name_buf = {nullptr, 5};
  envoy_dynamic_module_callback_listener_filter_set_requested_server_name(filterPtr(), name_buf);
}

// =============================================================================
// Tests for set_requested_application_protocols.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRequestedApplicationProtocols) {
  std::vector<std::string> expected = {"h2", "http/1.1"};
  EXPECT_CALL(callbacks_.socket_, setRequestedApplicationProtocols(testing::_));

  char proto1[] = "h2";
  char proto2[] = "http/1.1";
  envoy_dynamic_module_type_module_buffer protocols[] = {{proto1, 2}, {proto2, 8}};

  envoy_dynamic_module_callback_listener_filter_set_requested_application_protocols(filterPtr(),
                                                                                    protocols, 2);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRequestedApplicationProtocolsNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char proto1[] = "h2";
  envoy_dynamic_module_type_module_buffer protocols[] = {{proto1, 2}};

  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_set_requested_application_protocols(
      static_cast<void*>(filter.get()), protocols, 1);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRequestedApplicationProtocolsNullArray) {
  envoy_dynamic_module_callback_listener_filter_set_requested_application_protocols(filterPtr(),
                                                                                    nullptr, 1);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRequestedApplicationProtocolsZeroCount) {
  char proto1[] = "h2";
  envoy_dynamic_module_type_module_buffer protocols[] = {{proto1, 2}};

  envoy_dynamic_module_callback_listener_filter_set_requested_application_protocols(filterPtr(),
                                                                                    protocols, 0);
}

// =============================================================================
// Tests for `set_ja3_hash`.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetJa3Hash) {
  EXPECT_CALL(callbacks_.socket_, setJA3Hash("abc123"));

  char hash[] = "abc123";
  envoy_dynamic_module_type_module_buffer hash_buf = {hash, 6};
  envoy_dynamic_module_callback_listener_filter_set_ja3_hash(filterPtr(), hash_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetJa3HashNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char hash[] = "abc123";
  envoy_dynamic_module_type_module_buffer hash_buf = {hash, 6};
  envoy_dynamic_module_callback_listener_filter_set_ja3_hash(static_cast<void*>(filter.get()),
                                                             hash_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetJa3HashNullHash) {
  envoy_dynamic_module_type_module_buffer hash_buf = {nullptr, 6};
  envoy_dynamic_module_callback_listener_filter_set_ja3_hash(filterPtr(), hash_buf);
}

// =============================================================================
// Tests for `set_ja4_hash`.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetJa4Hash) {
  EXPECT_CALL(callbacks_.socket_, setJA4Hash("def456"));

  char hash[] = "def456";
  envoy_dynamic_module_type_module_buffer hash_buf = {hash, 6};
  envoy_dynamic_module_callback_listener_filter_set_ja4_hash(filterPtr(), hash_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetJa4HashNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char hash[] = "def456";
  envoy_dynamic_module_type_module_buffer hash_buf = {hash, 6};
  envoy_dynamic_module_callback_listener_filter_set_ja4_hash(static_cast<void*>(filter.get()),
                                                             hash_buf);
}

// =============================================================================
// Tests for get_requested_server_name.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRequestedServerName) {
  EXPECT_CALL(callbacks_.socket_, requestedServerName())
      .WillOnce(testing::Return(absl::string_view("example.com")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok =
      envoy_dynamic_module_callback_listener_filter_get_requested_server_name(filterPtr(), &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(11, result.length);
  EXPECT_EQ("example.com", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRequestedServerNameEmpty) {
  EXPECT_CALL(callbacks_.socket_, requestedServerName())
      .WillOnce(testing::Return(absl::string_view("")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok =
      envoy_dynamic_module_callback_listener_filter_get_requested_server_name(filterPtr(), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRequestedServerNameNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_requested_server_name(
      static_cast<void*>(filter.get()), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

// =============================================================================
// Tests for get_detected_transport_protocol.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDetectedTransportProtocol) {
  EXPECT_CALL(callbacks_.socket_, detectedTransportProtocol())
      .WillOnce(testing::Return(absl::string_view("tls")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_detected_transport_protocol(
      filterPtr(), &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(3, result.length);
  EXPECT_EQ("tls", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDetectedTransportProtocolEmpty) {
  EXPECT_CALL(callbacks_.socket_, detectedTransportProtocol())
      .WillOnce(testing::Return(absl::string_view("")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_detected_transport_protocol(
      filterPtr(), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDetectedTransportProtocolNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_detected_transport_protocol(
      static_cast<void*>(filter.get()), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

// =============================================================================
// Tests for get_requested_application_protocols.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRequestedApplicationProtocols) {
  std::vector<std::string> protocols = {"h2", "http/1.1"};
  EXPECT_CALL(callbacks_.socket_, requestedApplicationProtocols())
      .WillRepeatedly(testing::ReturnRef(protocols));

  size_t size =
      envoy_dynamic_module_callback_listener_filter_get_requested_application_protocols_size(
          filterPtr());
  EXPECT_EQ(2, size);

  std::vector<envoy_dynamic_module_type_envoy_buffer> out(size, {nullptr, 0});
  bool ok = envoy_dynamic_module_callback_listener_filter_get_requested_application_protocols(
      filterPtr(), out.data());
  EXPECT_TRUE(ok);
  EXPECT_EQ("h2", std::string(out[0].ptr, out[0].length));
  EXPECT_EQ("http/1.1", std::string(out[1].ptr, out[1].length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRequestedApplicationProtocolsEmpty) {
  std::vector<std::string> protocols;
  EXPECT_CALL(callbacks_.socket_, requestedApplicationProtocols())
      .WillOnce(testing::ReturnRef(protocols));

  size_t size =
      envoy_dynamic_module_callback_listener_filter_get_requested_application_protocols_size(
          filterPtr());
  EXPECT_EQ(0, size);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       GetRequestedApplicationProtocolsSizeNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  size_t size =
      envoy_dynamic_module_callback_listener_filter_get_requested_application_protocols_size(
          static_cast<void*>(filter.get()));
  EXPECT_EQ(0, size);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRequestedApplicationProtocolsNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer out = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_requested_application_protocols(
      static_cast<void*>(filter.get()), &out);
  EXPECT_FALSE(ok);
}

// =============================================================================
// Tests for `get_ja3_hash`.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetJa3Hash) {
  EXPECT_CALL(callbacks_.socket_, ja3Hash()).WillOnce(testing::Return(absl::string_view("abc123")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ja3_hash(filterPtr(), &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(6, result.length);
  EXPECT_EQ("abc123", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetJa3HashEmpty) {
  EXPECT_CALL(callbacks_.socket_, ja3Hash()).WillOnce(testing::Return(absl::string_view("")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ja3_hash(filterPtr(), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetJa3HashNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ja3_hash(
      static_cast<void*>(filter.get()), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

// =============================================================================
// Tests for `get_ja4_hash`.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetJa4Hash) {
  EXPECT_CALL(callbacks_.socket_, ja4Hash()).WillOnce(testing::Return(absl::string_view("def456")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ja4_hash(filterPtr(), &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(6, result.length);
  EXPECT_EQ("def456", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetJa4HashEmpty) {
  EXPECT_CALL(callbacks_.socket_, ja4Hash()).WillOnce(testing::Return(absl::string_view("")));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ja4_hash(filterPtr(), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetJa4HashNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ja4_hash(
      static_cast<void*>(filter.get()), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

// =============================================================================
// Tests for is_ssl.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, IsSslTrue) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  callbacks_.socket_.connection_info_provider_->setSslConnection(ssl);

  bool result = envoy_dynamic_module_callback_listener_filter_is_ssl(filterPtr());
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, IsSslFalse) {
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  bool result = envoy_dynamic_module_callback_listener_filter_is_ssl(filterPtr());
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, IsSslNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  bool result =
      envoy_dynamic_module_callback_listener_filter_is_ssl(static_cast<void*>(filter.get()));
  EXPECT_FALSE(result);
}

// =============================================================================
// Tests for get_ssl_uri_sans.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslUriSans) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://example.com/sa", "spiffe://example.com/sb"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  callbacks_.socket_.connection_info_provider_->setSslConnection(ssl);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans_size(filterPtr());
  EXPECT_EQ(2, size);

  std::vector<envoy_dynamic_module_type_envoy_buffer> out(size, {nullptr, 0});
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans(filterPtr(), out.data());
  EXPECT_TRUE(ok);
  EXPECT_EQ("spiffe://example.com/sa", std::string(out[0].ptr, out[0].length));
  EXPECT_EQ("spiffe://example.com/sb", std::string(out[1].ptr, out[1].length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslUriSansEmpty) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans;
  EXPECT_CALL(*ssl, uriSanPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  callbacks_.socket_.connection_info_provider_->setSslConnection(ssl);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans_size(filterPtr());
  EXPECT_EQ(0, size);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslUriSansNoSsl) {
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans_size(filterPtr());
  EXPECT_EQ(0, size);

  envoy_dynamic_module_type_envoy_buffer out = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans(filterPtr(), &out);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslUriSansNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans_size(
      static_cast<void*>(filter.get()));
  EXPECT_EQ(0, size);

  envoy_dynamic_module_type_envoy_buffer out = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_uri_sans(
      static_cast<void*>(filter.get()), &out);
  EXPECT_FALSE(ok);
}

// =============================================================================
// Tests for get_ssl_dns_sans.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslDnsSans) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"example.com", "www.example.com"};
  EXPECT_CALL(*ssl, dnsSansPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  callbacks_.socket_.connection_info_provider_->setSslConnection(ssl);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans_size(filterPtr());
  EXPECT_EQ(2, size);

  std::vector<envoy_dynamic_module_type_envoy_buffer> out(size, {nullptr, 0});
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans(filterPtr(), out.data());
  EXPECT_TRUE(ok);
  EXPECT_EQ("example.com", std::string(out[0].ptr, out[0].length));
  EXPECT_EQ("www.example.com", std::string(out[1].ptr, out[1].length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslDnsSansEmpty) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans;
  EXPECT_CALL(*ssl, dnsSansPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  callbacks_.socket_.connection_info_provider_->setSslConnection(ssl);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans_size(filterPtr());
  EXPECT_EQ(0, size);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslDnsSansNoSsl) {
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans_size(filterPtr());
  EXPECT_EQ(0, size);

  envoy_dynamic_module_type_envoy_buffer out = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans(filterPtr(), &out);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslDnsSansNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  size_t size = envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans_size(
      static_cast<void*>(filter.get()));
  EXPECT_EQ(0, size);

  envoy_dynamic_module_type_envoy_buffer out = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_dns_sans(
      static_cast<void*>(filter.get()), &out);
  EXPECT_FALSE(ok);
}

// =============================================================================
// Tests for get_ssl_subject.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslSubject) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::string subject = "CN=example.com";
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(testing::ReturnRef(subject));

  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  callbacks_.socket_.connection_info_provider_->setSslConnection(ssl);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_subject(filterPtr(), &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ("CN=example.com", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslSubjectNoSsl) {
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_subject(filterPtr(), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSslSubjectNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  bool ok = envoy_dynamic_module_callback_listener_filter_get_ssl_subject(
      static_cast<void*>(filter.get()), &result);
  EXPECT_FALSE(ok);
  EXPECT_EQ(nullptr, result.ptr);
  EXPECT_EQ(0, result.length);
}

// =============================================================================
// Tests for get_remote_address.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRemoteAddressWithIp) {
  // Set up the connection info provider on the socket mock.
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_remote_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(found);
  EXPECT_GT(address_out.length, 0);
  EXPECT_NE(nullptr, address_out.ptr);
  EXPECT_EQ(8080, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRemoteAddressNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_remote_address(
      static_cast<void*>(filter.get()), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetRemoteAddressNonIp) {
  // Use a pipe address which has no IP.
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/test.sock");
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(pipe, pipe);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_remote_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

// =============================================================================
// Tests for get_local_address.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetLocalAddressWithIp) {
  auto address = Network::Utility::parseInternetAddressNoThrow("5.6.7.8", 9090);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_local_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(found);
  EXPECT_GT(address_out.length, 0);
  EXPECT_NE(nullptr, address_out.ptr);
  EXPECT_EQ(9090, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetLocalAddressNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_local_address(
      static_cast<void*>(filter.get()), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetLocalAddressNonIp) {
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/test.sock");
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(pipe, pipe);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_local_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

// =============================================================================
// Tests for get_direct_remote_address / get_direct_local_address.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDirectRemoteAddressUsesDirectAddress) {
  auto remote_address = Network::Utility::parseInternetAddressNoThrow("10.0.0.2", 443);
  auto direct_remote = Network::Utility::parseInternetAddressNoThrow("192.168.1.10", 15000);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(remote_address, remote_address);
  callbacks_.socket_.connection_info_provider_->setDirectRemoteAddressForTest(direct_remote);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_direct_remote_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(found);
  EXPECT_EQ(direct_remote->ip()->port(), port_out);
  EXPECT_EQ(direct_remote->ip()->addressAsString(),
            std::string(address_out.ptr, address_out.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDirectRemoteAddressNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_direct_remote_address(
      static_cast<void*>(filter.get()), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDirectRemoteAddressNonIp) {
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/test.sock");
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(pipe, pipe);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_direct_remote_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDirectLocalAddressUsesDirectAddress) {
  auto local_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(local_address, local_address);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_direct_local_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(found);
  EXPECT_EQ(8080, port_out);
  EXPECT_EQ(local_address->ip()->addressAsString(),
            std::string(address_out.ptr, address_out.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDirectLocalAddressNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_direct_local_address(
      static_cast<void*>(filter.get()), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDirectLocalAddressNonIp) {
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/test.sock");
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(pipe, pipe);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_direct_local_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

// =============================================================================
// Tests for get_original_dst.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetOriginalDstReturnsFalseWhenUnavailable) {
  auto address = Network::Utility::parseInternetAddressNoThrow("10.0.0.3", 8443);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_original_dst(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetOriginalDstNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_original_dst(
      static_cast<void*>(filter.get()), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetOriginalDstNonIpAddress) {
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/test.sock");
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(pipe, pipe);

  // Mock addressType to return Pipe so the non-IP check is triggered.
  ON_CALL(callbacks_.socket_, addressType())
      .WillByDefault(testing::Return(Network::Address::Type::Pipe));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_original_dst(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

#ifdef SOL_IP
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetOriginalDstSuccessIpv4) {
  auto address = Network::Utility::parseInternetAddressNoThrow("10.0.0.3", 8443);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  // Set up mock IoHandle to return a valid fd.
  auto mock_io_handle = std::make_unique<NiceMock<Network::MockIoHandle>>();
  auto* mock_io_handle_ptr = mock_io_handle.get();
  EXPECT_CALL(*mock_io_handle_ptr, fdDoNotUse()).WillRepeatedly(testing::Return(5));
  EXPECT_CALL(callbacks_.socket_, ioHandle())
      .WillRepeatedly(testing::ReturnRef(*mock_io_handle_ptr));
  callbacks_.socket_.io_handle_ = std::move(mock_io_handle);

  // Mock addressType to return IP.
  ON_CALL(callbacks_.socket_, addressType())
      .WillByDefault(testing::Return(Network::Address::Type::Ip));

  // Mock ipVersion for getOriginalDst.
  EXPECT_CALL(callbacks_.socket_, ipVersion())
      .WillRepeatedly(testing::Return(Network::Address::IpVersion::v4));

  // Mock getSocketOption to return a valid SO_ORIGINAL_DST address.
  sockaddr_storage storage;
  auto& sin = reinterpret_cast<sockaddr_in&>(storage);
  sin.sin_family = AF_INET;
  sin.sin_port = htons(9527);
  sin.sin_addr.s_addr = inet_addr("12.34.56.78");

  EXPECT_CALL(callbacks_.socket_, getSocketOption(testing::Eq(SOL_IP), testing::Eq(SO_ORIGINAL_DST),
                                                  testing::_, testing::_))
      .WillOnce(
          testing::DoAll(SetArg2Sockaddr(storage), testing::Return(Api::SysCallIntResult{0, 0})));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool found = envoy_dynamic_module_callback_listener_filter_get_original_dst(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(found);
  EXPECT_NE(nullptr, address_out.ptr);
  EXPECT_GT(address_out.length, 0);
  EXPECT_EQ("12.34.56.78", std::string(address_out.ptr, address_out.length));
  EXPECT_EQ(9527, port_out);
}
#endif // SOL_IP

// =============================================================================
// Tests for get_address_type and is_local_address_restored.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAddressTypePipe) {
  ON_CALL(callbacks_.socket_, addressType())
      .WillByDefault(testing::Return(Network::Address::Type::Pipe));
  auto type = envoy_dynamic_module_callback_listener_filter_get_address_type(filterPtr());
  EXPECT_EQ(envoy_dynamic_module_type_address_type_Pipe, type);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAddressTypeIp) {
  ON_CALL(callbacks_.socket_, addressType())
      .WillByDefault(testing::Return(Network::Address::Type::Ip));
  auto type = envoy_dynamic_module_callback_listener_filter_get_address_type(filterPtr());
  EXPECT_EQ(envoy_dynamic_module_type_address_type_Ip, type);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAddressTypeEnvoyInternal) {
  ON_CALL(callbacks_.socket_, addressType())
      .WillByDefault(testing::Return(Network::Address::Type::EnvoyInternal));
  auto type = envoy_dynamic_module_callback_listener_filter_get_address_type(filterPtr());
  EXPECT_EQ(envoy_dynamic_module_type_address_type_EnvoyInternal, type);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAddressTypeNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  auto type = envoy_dynamic_module_callback_listener_filter_get_address_type(
      static_cast<void*>(filter.get()));
  EXPECT_EQ(envoy_dynamic_module_type_address_type_Unknown, type);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, IsLocalAddressRestoredTrueAfterRestore) {
  auto local_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 80);
  auto restored = Network::Utility::parseInternetAddressNoThrow("127.0.0.2", 81);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(local_address, local_address);
  callbacks_.socket_.connection_info_provider_->restoreLocalAddress(restored);

  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_is_local_address_restored(filterPtr()));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, IsLocalAddressRestoredFalseBeforeRestore) {
  auto local_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 80);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(local_address, local_address);

  EXPECT_FALSE(
      envoy_dynamic_module_callback_listener_filter_is_local_address_restored(filterPtr()));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, IsLocalAddressRestoredNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_is_local_address_restored(
      static_cast<void*>(filter.get())));
}

// =============================================================================
// Tests for set_remote_address.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRemoteAddressIpv4) {
  // Set up initial connection info provider.
  auto local_address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 80);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(local_address, local_address);

  char address[] = "10.0.0.1";
  envoy_dynamic_module_type_module_buffer addr_buf = {address, 8};
  bool result = envoy_dynamic_module_callback_listener_filter_set_remote_address(
      filterPtr(), addr_buf, 8080, false);
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRemoteAddressIpv6) {
  auto local_address = Network::Utility::parseInternetAddressNoThrow("::1", 80);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(local_address, local_address);

  char address[] = "2001:db8::1";
  envoy_dynamic_module_type_module_buffer addr_buf = {address, 11};
  bool result = envoy_dynamic_module_callback_listener_filter_set_remote_address(
      filterPtr(), addr_buf, 8080, true);
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRemoteAddressInvalidAddress) {
  char address[] = "invalid";
  envoy_dynamic_module_type_module_buffer addr_buf = {address, 7};
  bool result = envoy_dynamic_module_callback_listener_filter_set_remote_address(
      filterPtr(), addr_buf, 8080, false);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRemoteAddressNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char address[] = "10.0.0.1";
  envoy_dynamic_module_type_module_buffer addr_buf = {address, 8};
  bool result = envoy_dynamic_module_callback_listener_filter_set_remote_address(
      static_cast<void*>(filter.get()), addr_buf, 8080, false);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetRemoteAddressNullAddress) {
  envoy_dynamic_module_type_module_buffer addr_buf = {nullptr, 8};
  bool result = envoy_dynamic_module_callback_listener_filter_set_remote_address(
      filterPtr(), addr_buf, 8080, false);
  EXPECT_FALSE(result);
}

// =============================================================================
// Tests for restore_local_address.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, RestoreLocalAddressIpv4) {
  auto remote_address = Network::Utility::parseInternetAddressNoThrow("192.168.1.1", 80);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(remote_address, remote_address);

  char address[] = "10.0.0.1";
  envoy_dynamic_module_type_module_buffer addr_buf = {address, 8};
  bool result = envoy_dynamic_module_callback_listener_filter_restore_local_address(
      filterPtr(), addr_buf, 9090, false);
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, RestoreLocalAddressInvalidAddress) {
  char address[] = "not_an_ip";
  envoy_dynamic_module_type_module_buffer addr_buf = {address, 9};
  bool result = envoy_dynamic_module_callback_listener_filter_restore_local_address(
      filterPtr(), addr_buf, 9090, false);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, RestoreLocalAddressNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char address[] = "10.0.0.1";
  envoy_dynamic_module_type_module_buffer addr_buf = {address, 8};
  bool result = envoy_dynamic_module_callback_listener_filter_restore_local_address(
      static_cast<void*>(filter.get()), addr_buf, 9090, false);
  EXPECT_FALSE(result);
}

// =============================================================================
// Tests for continue_filter_chain.
// =============================================================================

namespace {

// What the module hooks below saw, which they reach through statics since a module hook is a C
// function pointer.
bool g_hook_ran = false;
bool g_remote_address_found_after_continue = false;

// Continues the chain and then reads the remote address, the way a module that accepts a socket
// and then records its address does.
void continueThenReadRemoteAddress(envoy_dynamic_module_type_listener_filter_envoy_ptr filter_ptr) {
  envoy_dynamic_module_callback_listener_filter_continue_filter_chain(filter_ptr, true);
  envoy_dynamic_module_type_envoy_buffer address = {nullptr, 0};
  uint32_t port = 0;
  g_remote_address_found_after_continue =
      envoy_dynamic_module_callback_listener_filter_get_remote_address(filter_ptr, &address, &port);
  g_hook_ran = true;
}

void onScheduledContinueThenRead(envoy_dynamic_module_type_listener_filter_envoy_ptr filter_ptr,
                                 envoy_dynamic_module_type_listener_filter_module_ptr, uint64_t) {
  continueThenReadRemoteAddress(filter_ptr);
}

envoy_dynamic_module_type_on_listener_filter_status
onAcceptContinueThenRead(envoy_dynamic_module_type_listener_filter_envoy_ptr filter_ptr,
                         envoy_dynamic_module_type_listener_filter_module_ptr) {
  continueThenReadRemoteAddress(filter_ptr);
  return envoy_dynamic_module_type_on_listener_filter_status_StopIteration;
}

envoy_dynamic_module_type_on_listener_filter_status
onDataContinueThenRead(envoy_dynamic_module_type_listener_filter_envoy_ptr filter_ptr,
                       envoy_dynamic_module_type_listener_filter_module_ptr, size_t) {
  continueThenReadRemoteAddress(filter_ptr);
  return envoy_dynamic_module_type_on_listener_filter_status_StopIteration;
}

void onCloseContinueThenRead(envoy_dynamic_module_type_listener_filter_envoy_ptr filter_ptr,
                             envoy_dynamic_module_type_listener_filter_module_ptr) {
  continueThenReadRemoteAddress(filter_ptr);
}

void onCalloutDoneContinueThenRead(envoy_dynamic_module_type_listener_filter_envoy_ptr filter_ptr,
                                   envoy_dynamic_module_type_listener_filter_module_ptr, uint64_t,
                                   envoy_dynamic_module_type_http_callout_result,
                                   envoy_dynamic_module_type_envoy_http_header*, size_t,
                                   envoy_dynamic_module_type_envoy_buffer*, size_t) {
  continueThenReadRemoteAddress(filter_ptr);
}

} // namespace

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ContinueFilterChainSuccess) {
  EXPECT_CALL(callbacks_, continueFilterChain(true));
  envoy_dynamic_module_callback_listener_filter_continue_filter_chain(filterPtr(), true);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ContinueFilterChainFailure) {
  EXPECT_CALL(callbacks_, continueFilterChain(false));
  envoy_dynamic_module_callback_listener_filter_continue_filter_chain(filterPtr(), false);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ContinueFilterChainNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_continue_filter_chain(
      static_cast<void*>(filter.get()), true);
}

// A continue from a scheduled event runs at once, since the socket is not inside one of its hooks.
// With the last filter it moves the socket to the new connection, so a callback after it in the
// same hook must not reach the socket.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ContinueFromScheduledEventDropsCallbacks) {
  modelSocketMovedByContinue();
  filter_config_->on_listener_filter_scheduled_ = onScheduledContinueThenRead;
  g_hook_ran = false;
  g_remote_address_found_after_continue = true;

  EXPECT_CALL(callbacks_, continueFilterChain(true));
  filter_->onScheduled(1);

  EXPECT_TRUE(g_hook_ran);
  EXPECT_FALSE(g_remote_address_found_after_continue);
  EXPECT_TRUE(socket_moved_);
  EXPECT_EQ(nullptr, filter_->callbacks());
}

// A failed continue never moves the socket, which stays until the hook returns, so the callbacks
// stay too.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ContinueFailureFromScheduledEventKeepsCallbacks) {
  EXPECT_CALL(callbacks_, continueFilterChain(false));
  filter_config_->on_listener_filter_scheduled_ =
      [](envoy_dynamic_module_type_listener_filter_envoy_ptr filter_ptr,
         envoy_dynamic_module_type_listener_filter_module_ptr, uint64_t) {
        envoy_dynamic_module_callback_listener_filter_continue_filter_chain(filter_ptr, false);
      };
  filter_->onScheduled(1);
  EXPECT_EQ(&callbacks_, filter_->callbacks());
}

// A continue from inside one of the hooks the socket calls is deferred by the socket until the hook
// returns, so the callbacks stay valid for the rest of the hook.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ContinueFromAcceptHooksKeepsCallbacks) {
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  Buffer::OwnedImpl buffer("data");
  MockListenerFilterBuffer mock_buffer(buffer);

  // on_accept.
  filter_config_->on_listener_filter_on_accept_ = onAcceptContinueThenRead;
  auto accept_filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  g_remote_address_found_after_continue = false;
  EXPECT_CALL(callbacks_, continueFilterChain(true));
  accept_filter->onAccept(callbacks_);
  EXPECT_TRUE(g_remote_address_found_after_continue);
  EXPECT_EQ(&callbacks_, accept_filter->callbacks());

  // on_data.
  filter_config_->on_listener_filter_on_data_ = onDataContinueThenRead;
  g_remote_address_found_after_continue = false;
  EXPECT_CALL(callbacks_, continueFilterChain(true));
  accept_filter->onData(mock_buffer);
  EXPECT_TRUE(g_remote_address_found_after_continue);
  EXPECT_EQ(&callbacks_, accept_filter->callbacks());

  // on_close.
  filter_config_->on_listener_filter_on_close_ = onCloseContinueThenRead;
  g_remote_address_found_after_continue = false;
  EXPECT_CALL(callbacks_, continueFilterChain(true));
  accept_filter->onClose();
  EXPECT_TRUE(g_remote_address_found_after_continue);
  EXPECT_EQ(&callbacks_, accept_filter->callbacks());

  // A scheduled event after them runs outside the hooks, so it drops the callbacks.
  filter_config_->on_listener_filter_scheduled_ = onScheduledContinueThenRead;
  EXPECT_CALL(callbacks_, continueFilterChain(true));
  accept_filter->onScheduled(1);
  EXPECT_EQ(nullptr, accept_filter->callbacks());
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, UseOriginalDst) {
  EXPECT_CALL(callbacks_, useOriginalDst(true));
  envoy_dynamic_module_callback_listener_filter_use_original_dst(filterPtr(), true);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, UseOriginalDstNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_callback_listener_filter_use_original_dst(static_cast<void*>(filter.get()),
                                                                 false);
}

// =============================================================================
// Tests for close_socket.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, CloseSocketWithDetails) {
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(callbacks_.socket_, ioHandle()).WillOnce(testing::ReturnRef(io_handle));
  EXPECT_CALL(io_handle, isOpen()).WillOnce(testing::Return(true));
  EXPECT_CALL(io_handle, close())
      .WillOnce(testing::Return(testing::ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  EXPECT_CALL(callbacks_.stream_info_,
              setConnectionTerminationDetails(absl::string_view("connection_rejected")));

  char details[] = "connection_rejected";
  envoy_dynamic_module_type_module_buffer details_buf = {details, 19};
  envoy_dynamic_module_callback_listener_filter_close_socket(filterPtr(), details_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, CloseSocketEmptyDetails) {
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(callbacks_.socket_, ioHandle()).WillOnce(testing::ReturnRef(io_handle));
  EXPECT_CALL(io_handle, isOpen()).WillOnce(testing::Return(true));
  EXPECT_CALL(io_handle, close())
      .WillOnce(testing::Return(testing::ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  // Empty details should not call setConnectionTerminationDetails.
  EXPECT_CALL(callbacks_.stream_info_, setConnectionTerminationDetails(testing::_)).Times(0);

  envoy_dynamic_module_type_module_buffer details_buf = {nullptr, 0};
  envoy_dynamic_module_callback_listener_filter_close_socket(filterPtr(), details_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, CloseSocketAlreadyClosed) {
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(callbacks_.socket_, ioHandle()).WillOnce(testing::ReturnRef(io_handle));
  EXPECT_CALL(io_handle, isOpen()).WillOnce(testing::Return(false));
  // A closed socket is not closed again, and the details of its first close are kept.
  EXPECT_CALL(io_handle, close()).Times(0);
  EXPECT_CALL(callbacks_.stream_info_, setConnectionTerminationDetails(testing::_)).Times(0);

  char details[] = "filter panic";
  envoy_dynamic_module_type_module_buffer details_buf = {details, 12};
  envoy_dynamic_module_callback_listener_filter_close_socket(filterPtr(), details_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, CloseSocketNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char details[] = "connection_rejected";
  envoy_dynamic_module_type_module_buffer details_buf = {details, 19};
  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_close_socket(static_cast<void*>(filter.get()),
                                                             details_buf);
}

// =============================================================================
// Tests for write_to_socket.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, WriteToSocketSuccess) {
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(callbacks_.socket_, ioHandle()).WillOnce(testing::ReturnRef(io_handle));
  EXPECT_CALL(io_handle, write(testing::_))
      .WillOnce([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        uint64_t len = buffer.length();
        buffer.drain(len);
        return {len, Api::IoError::none()};
      });

  char data[] = "S";
  envoy_dynamic_module_type_module_buffer data_buf = {data, 1};
  int64_t result =
      envoy_dynamic_module_callback_listener_filter_write_to_socket(filterPtr(), data_buf);
  EXPECT_EQ(1, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, WriteToSocketMultipleBytes) {
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(callbacks_.socket_, ioHandle()).WillOnce(testing::ReturnRef(io_handle));
  EXPECT_CALL(io_handle, write(testing::_))
      .WillOnce([](Buffer::Instance& buffer) -> Api::IoCallUint64Result {
        uint64_t len = buffer.length();
        buffer.drain(len);
        return {len, Api::IoError::none()};
      });

  char data[] = "hello world";
  envoy_dynamic_module_type_module_buffer data_buf = {data, 11};
  int64_t result =
      envoy_dynamic_module_callback_listener_filter_write_to_socket(filterPtr(), data_buf);
  EXPECT_EQ(11, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, WriteToSocketNullData) {
  envoy_dynamic_module_type_module_buffer data_buf = {nullptr, 5};
  int64_t result =
      envoy_dynamic_module_callback_listener_filter_write_to_socket(filterPtr(), data_buf);
  EXPECT_EQ(-1, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, WriteToSocketZeroLength) {
  char data[] = "hello";
  envoy_dynamic_module_type_module_buffer data_buf = {data, 0};
  int64_t result =
      envoy_dynamic_module_callback_listener_filter_write_to_socket(filterPtr(), data_buf);
  EXPECT_EQ(-1, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, WriteToSocketNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char data[] = "S";
  envoy_dynamic_module_type_module_buffer data_buf = {data, 1};
  int64_t result = envoy_dynamic_module_callback_listener_filter_write_to_socket(
      static_cast<void*>(filter.get()), data_buf);
  EXPECT_EQ(-1, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, WriteToSocketIoError) {
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(callbacks_.socket_, ioHandle()).WillOnce(testing::ReturnRef(io_handle));
  EXPECT_CALL(io_handle, write(testing::_))
      .WillOnce([](Buffer::Instance&) -> Api::IoCallUint64Result {
        return {0, Network::IoSocketError::create(ECONNRESET)};
      });

  char data[] = "S";
  envoy_dynamic_module_type_module_buffer data_buf = {data, 1};
  int64_t result =
      envoy_dynamic_module_callback_listener_filter_write_to_socket(filterPtr(), data_buf);
  EXPECT_EQ(-1, result);
}

// =============================================================================
// Tests for set_dynamic_metadata.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadata) {
  EXPECT_CALL(callbacks_.stream_info_, setDynamicMetadata(std::string("test_ns"), testing::_));

  char ns[] = "test_ns";
  char key[] = "my_key";
  char value[] = "my_value";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 6};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 8};
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string(filterPtr(), ns_buf,
                                                                            key_buf, value_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char ns[] = "test_ns";
  char key[] = "my_key";
  char value[] = "my_value";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 6};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 8};
  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string(
      static_cast<void*>(filter.get()), ns_buf, key_buf, value_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNullNamespace) {
  char key[] = "my_key";
  char value[] = "my_value";
  envoy_dynamic_module_type_module_buffer ns_buf = {nullptr, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 6};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 8};
  // Should not crash with null namespace.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string(filterPtr(), ns_buf,
                                                                            key_buf, value_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNullKey) {
  char ns[] = "test_ns";
  char value[] = "my_value";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {nullptr, 6};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 8};
  // Should not crash with null key.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string(filterPtr(), ns_buf,
                                                                            key_buf, value_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNullValue) {
  char ns[] = "test_ns";
  char key[] = "my_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 6};
  envoy_dynamic_module_type_module_buffer value_buf = {nullptr, 8};
  // Should not crash with null value.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string(filterPtr(), ns_buf,
                                                                            key_buf, value_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataStringBatch) {
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(callbacks_, dynamicMetadata()).WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(callbacks_, setDynamicMetadata(std::string("test_ns"), testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())["test_ns"]));

  char ns[] = "test_ns";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};

  // A batch sets every entry, and within the batch a later duplicate key wins.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> entries = {
      {"k1", 2, "v1", 2},
      {"k2", 2, "v2", 2},
      {"k1", 2, "v1b", 3},
  };
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string_batch(
      filterPtr(), ns_buf, entries.data(), entries.size());

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
      filterPtr(), ns_buf, {"k1", 2}, &result));
  EXPECT_EQ("v1b", std::string(result.ptr, result.length));
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
      filterPtr(), ns_buf, {"k2", 2}, &result));
  EXPECT_EQ("v2", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataStringBatchEmpty) {
  // An empty batch is a no-op and must not set any metadata.
  EXPECT_CALL(callbacks_, setDynamicMetadata(testing::_, testing::_)).Times(0);

  char ns[] = "test_ns";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string_batch(
      filterPtr(), ns_buf, nullptr, 0);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataStringBatchNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char ns[] = "test_ns";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  std::vector<envoy_dynamic_module_type_module_key_value_pair> entries = {{"k1", 2, "v1", 2}};
  // Should not crash with null callbacks.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_string_batch(
      static_cast<void*>(filter.get()), ns_buf, entries.data(), entries.size());
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataStruct) {
  const std::string ns = "test_ns";
  const auto& metadata = callbacks_.stream_info_.metadata_;
  // Only the two non-empty structs that parse reach the stream info.
  EXPECT_CALL(callbacks_.stream_info_, setDynamicMetadata(ns, testing::_)).Times(2);

  // A nested struct round trips into the namespace.
  Protobuf::Struct nested;
  (*(*nested.mutable_fields())["outer"].mutable_struct_value()->mutable_fields())["inner"]
      .set_string_value("value");
  (*nested.mutable_fields())["key"].set_string_value("old");
  std::string serialized;
  ASSERT_TRUE(nested.SerializeToString(&serialized));
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(
      filterPtr(), {ns.data(), ns.size()}, {serialized.data(), serialized.size()}));
  EXPECT_EQ("value", metadata.filter_metadata()
                         .at(ns)
                         .fields()
                         .at("outer")
                         .struct_value()
                         .fields()
                         .at("inner")
                         .string_value());

  // A later struct overwrites the keys it sets and keeps the others.
  Protobuf::Struct update;
  (*update.mutable_fields())["key"].set_string_value("new");
  ASSERT_TRUE(update.SerializeToString(&serialized));
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(
      filterPtr(), {ns.data(), ns.size()}, {serialized.data(), serialized.size()}));
  EXPECT_EQ("new", metadata.filter_metadata().at(ns).fields().at("key").string_value());
  EXPECT_TRUE(metadata.filter_metadata().at(ns).fields().contains("outer"));

  // An empty struct does not create the namespace, and a buffer that does not parse as a
  // google.protobuf.Struct is rejected.
  const std::string invalid = serialized + '\x0f';
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(
      filterPtr(), {"empty_ns", 8}, {nullptr, 0}));
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(
      filterPtr(), {ns.data(), ns.size()}, {invalid.data(), invalid.size()}));
  EXPECT_FALSE(metadata.filter_metadata().contains("empty_ns"));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataStructNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(
      static_cast<void*>(filter.get()), {"test_ns", 7}, {"", 0}));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataStructNullNamespace) {
  Protobuf::Struct value;
  (*value.mutable_fields())["key"].set_string_value("value");
  std::string serialized;
  ASSERT_TRUE(value.SerializeToString(&serialized));
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(
      filterPtr(), {nullptr, 7}, {serialized.data(), serialized.size()}));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataStructNullValue) {
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_struct(
      filterPtr(), {"test_ns", 7}, {nullptr, 8}));
}

// =============================================================================
// Tests for set_filter_state.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterState) {
  char key[] = "my_state_key";
  char value[] = "my_state_value";
  envoy_dynamic_module_type_module_buffer key_buf = {key, 12};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 14};
  envoy_dynamic_module_callback_listener_filter_set_filter_state(filterPtr(), key_buf, value_buf);

  // Verify the state was set by retrieving it.
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  bool found = envoy_dynamic_module_callback_listener_filter_get_filter_state(filterPtr(), key_buf,
                                                                              &result_buf);
  EXPECT_TRUE(found);
  EXPECT_EQ(14, result_buf.length);
  EXPECT_NE(nullptr, result_buf.ptr);
  EXPECT_EQ("my_state_value", std::string(result_buf.ptr, result_buf.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char key[] = "my_state_key";
  char value[] = "my_state_value";
  envoy_dynamic_module_type_module_buffer key_buf = {key, 12};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 14};
  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_set_filter_state(static_cast<void*>(filter.get()),
                                                                 key_buf, value_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateNullKey) {
  char value[] = "my_state_value";
  envoy_dynamic_module_type_module_buffer key_buf = {nullptr, 12};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 14};
  // Should not crash with null key.
  envoy_dynamic_module_callback_listener_filter_set_filter_state(filterPtr(), key_buf, value_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateNullValue) {
  char key[] = "my_state_key";
  envoy_dynamic_module_type_module_buffer key_buf = {key, 12};
  envoy_dynamic_module_type_module_buffer value_buf = {nullptr, 14};
  // Should not crash with null value.
  envoy_dynamic_module_callback_listener_filter_set_filter_state(filterPtr(), key_buf, value_buf);
}

// =============================================================================
// Tests for get_filter_state.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetFilterStateExisting) {
  // First set a state.
  char key[] = "test_key";
  char value[] = "test_value";
  envoy_dynamic_module_type_module_buffer key_buf = {key, 8};
  envoy_dynamic_module_type_module_buffer value_buf = {value, 10};
  envoy_dynamic_module_callback_listener_filter_set_filter_state(filterPtr(), key_buf, value_buf);

  // Now retrieve it.
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  bool found = envoy_dynamic_module_callback_listener_filter_get_filter_state(filterPtr(), key_buf,
                                                                              &result_buf);
  EXPECT_TRUE(found);
  EXPECT_EQ(10, result_buf.length);
  EXPECT_NE(nullptr, result_buf.ptr);
  EXPECT_EQ("test_value", std::string(result_buf.ptr, result_buf.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetFilterStateNonExisting) {
  char key[] = "nonexistent_key";
  envoy_dynamic_module_type_module_buffer key_buf = {key, 15};
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  bool found = envoy_dynamic_module_callback_listener_filter_get_filter_state(filterPtr(), key_buf,
                                                                              &result_buf);
  EXPECT_FALSE(found);
  EXPECT_EQ(0, result_buf.length);
  EXPECT_EQ(nullptr, result_buf.ptr);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetFilterStateNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char key[] = "test_key";
  envoy_dynamic_module_type_module_buffer key_buf = {key, 8};
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  bool found = envoy_dynamic_module_callback_listener_filter_get_filter_state(
      static_cast<void*>(filter.get()), key_buf, &result_buf);
  EXPECT_FALSE(found);
  EXPECT_EQ(0, result_buf.length);
  EXPECT_EQ(nullptr, result_buf.ptr);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetFilterStateNullKey) {
  envoy_dynamic_module_type_module_buffer key_buf = {nullptr, 8};
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  bool found = envoy_dynamic_module_callback_listener_filter_get_filter_state(filterPtr(), key_buf,
                                                                              &result_buf);
  EXPECT_FALSE(found);
  EXPECT_EQ(0, result_buf.length);
  EXPECT_EQ(nullptr, result_buf.ptr);
}

// =============================================================================
// Tests for set_filter_state_typed / get_filter_state_typed.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateTyped) {
  std::string key = "envoy.test.listener_set_typed_object";
  std::string value = "typed_value";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), key_buf, value_buf));

  // The typed value is readable via the typed getter.
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
      filterPtr(), key_buf, &result_buf));
  EXPECT_EQ("typed_value", std::string(result_buf.ptr, result_buf.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ConsecutiveFilterStateGettersStayValid) {
  std::string key1 = "envoy.test.listener_set_typed_object";
  std::string value1 = "first_value";
  std::string key2 = "envoy.test.listener_set_typed_object_second";
  std::string value2 = "second_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), {key1.data(), key1.size()}, {value1.data(), value1.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), {key2.data(), key2.size()}, {value2.data(), value2.size()}));

  // The first view must stay valid after the second getter call.
  envoy_dynamic_module_type_envoy_buffer result1 = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
      filterPtr(), {key1.data(), key1.size()}, &result1));
  envoy_dynamic_module_type_envoy_buffer result2 = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
      filterPtr(), {key2.data(), key2.size()}, &result2));

  EXPECT_EQ(value1, std::string(result1.ptr, result1.length));
  EXPECT_EQ(value2, std::string(result2.ptr, result2.length));
}

// A nested hook keeps the outer scratch, and only the outermost hook clears it.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, FilterStateScratchClearedAtOutermostHook) {
  std::string key = "envoy.test.listener_set_typed_object";
  std::string value = "value";
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), {key.data(), key.size()}, {value.data(), value.size()}));

  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  {
    DynamicModuleListenerFilter::HookScope outer(*filter_);
    EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
        filterPtr(), {key.data(), key.size()}, &result));
    {
      DynamicModuleListenerFilter::HookScope inner(*filter_);
      EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
          filterPtr(), {key.data(), key.size()}, &result));
    }
    // A nested hook does not clear the scratch.
    EXPECT_EQ(filter_->filterStateScratchSizeForTest(), 2);
  }
  // The outermost hook clears the scratch.
  EXPECT_EQ(filter_->filterStateScratchSizeForTest(), 0);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateTypedNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  std::string key = "envoy.test.listener_set_typed_object";
  std::string value = "typed_value";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      static_cast<void*>(filter.get()), key_buf, value_buf));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateTypedNullKey) {
  std::string value = "typed_value";
  envoy_dynamic_module_type_module_buffer key_buf = {nullptr, 8};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), key_buf, value_buf));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateTypedNullValue) {
  std::string key = "envoy.test.listener_set_typed_object";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {nullptr, 8};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), key_buf, value_buf));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateTypedNoFactory) {
  std::string key = "nonexistent.factory.key";
  std::string value = "typed_value";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), key_buf, value_buf));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetFilterStateTypedBadValue) {
  std::string key = "envoy.test.listener_set_typed_object";
  std::string value = "BAD_VALUE";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_module_buffer value_buf = {value.data(), value.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_filter_state_typed(
      filterPtr(), key_buf, value_buf));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetFilterStateTypedNonExisting) {
  std::string key = "envoy.test.listener_set_typed_object";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
      filterPtr(), key_buf, &result_buf));
  EXPECT_EQ(0, result_buf.length);
  EXPECT_EQ(nullptr, result_buf.ptr);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetFilterStateTypedNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  std::string key = "envoy.test.listener_set_typed_object";
  envoy_dynamic_module_type_module_buffer key_buf = {key.data(), key.size()};
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
      static_cast<void*>(filter.get()), key_buf, &result_buf));
  EXPECT_EQ(0, result_buf.length);
  EXPECT_EQ(nullptr, result_buf.ptr);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetFilterStateTypedNullKey) {
  envoy_dynamic_module_type_module_buffer key_buf = {nullptr, 8};
  envoy_dynamic_module_type_envoy_buffer result_buf = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_filter_state_typed(
      filterPtr(), key_buf, &result_buf));
  EXPECT_EQ(0, result_buf.length);
  EXPECT_EQ(nullptr, result_buf.ptr);
}

// =============================================================================
// Tests for stream info helpers.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDownstreamTransportFailureReason) {
  EXPECT_CALL(callbacks_.stream_info_,
              setDownstreamTransportFailureReason(absl::string_view("tls_error")));

  char reason[] = "tls_error";
  envoy_dynamic_module_type_module_buffer reason_buf = {reason, 9};
  envoy_dynamic_module_callback_listener_filter_set_downstream_transport_failure_reason(filterPtr(),
                                                                                        reason_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDownstreamTransportFailureReasonNull) {
  envoy_dynamic_module_type_module_buffer reason_buf = {nullptr, 5};
  envoy_dynamic_module_callback_listener_filter_set_downstream_transport_failure_reason(filterPtr(),
                                                                                        reason_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       SetDownstreamTransportFailureReasonNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char reason[] = "tls_error";
  envoy_dynamic_module_type_module_buffer reason_buf = {reason, 9};
  envoy_dynamic_module_callback_listener_filter_set_downstream_transport_failure_reason(
      static_cast<void*>(filter.get()), reason_buf);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetConnectionStartTimeMs) {
  const std::chrono::system_clock::time_point start_time =
      std::chrono::system_clock::from_time_t(123);
  EXPECT_CALL(callbacks_.stream_info_, startTime()).WillOnce(testing::Return(start_time));

  const uint64_t millis =
      envoy_dynamic_module_callback_listener_filter_get_connection_start_time_ms(filterPtr());
  EXPECT_EQ(123000, millis);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetConnectionStartTimeMsNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  const uint64_t millis =
      envoy_dynamic_module_callback_listener_filter_get_connection_start_time_ms(
          static_cast<void*>(filter.get()));
  EXPECT_EQ(0, millis);
}

// =============================================================================
// Tests for get_dynamic_metadata and set_dynamic_typed_metadata.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataSuccess) {
  envoy::config::core::v3::Metadata metadata;
  (*metadata.mutable_filter_metadata())["test_ns"]
      .mutable_fields()
      ->operator[]("key1")
      .set_string_value("value1");

  expectDynamicMetadata(metadata);

  char ns[] = "test_ns";
  char key[] = "key1";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 4};
  envoy_dynamic_module_type_envoy_buffer value_out = {nullptr, 0};

  bool found = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
      filterPtr(), ns_buf, key_buf, &value_out);

  EXPECT_TRUE(found);
  EXPECT_NE(nullptr, value_out.ptr);
  EXPECT_EQ("value1", std::string(value_out.ptr, value_out.length));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataNamespaceNotFound) {
  envoy::config::core::v3::Metadata metadata;
  expectDynamicMetadata(metadata);

  char ns[] = "missing_ns";
  char key[] = "key1";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 10};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 4};
  envoy_dynamic_module_type_envoy_buffer value_out = {nullptr, 0};

  bool found = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
      filterPtr(), ns_buf, key_buf, &value_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, value_out.ptr);
  EXPECT_EQ(0, value_out.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataKeyNotFound) {
  envoy::config::core::v3::Metadata metadata;
  (*metadata.mutable_filter_metadata())["test_ns"]
      .mutable_fields()
      ->operator[]("key1")
      .set_string_value("value1");

  expectDynamicMetadata(metadata);

  char ns[] = "test_ns";
  char key[] = "missing_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 11};
  envoy_dynamic_module_type_envoy_buffer value_out = {nullptr, 0};

  bool found = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
      filterPtr(), ns_buf, key_buf, &value_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, value_out.ptr);
  EXPECT_EQ(0, value_out.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char ns[] = "test_ns";
  char key[] = "key1";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 4};
  envoy_dynamic_module_type_envoy_buffer value_out = {nullptr, 0};

  bool found = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
      static_cast<void*>(filter.get()), ns_buf, key_buf, &value_out);

  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, value_out.ptr);
  EXPECT_EQ(0, value_out.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicTypedMetadata) {
  const std::string ns = "test_ns";
  const auto& typed_metadata = callbacks_.stream_info_.metadata_.typed_filter_metadata();
  Protobuf::StringValue payload;
  Protobuf::Any any;

  // A packed Any round trips into the typed metadata with its type URL preserved.
  payload.set_value("hello");
  ASSERT_TRUE(any.PackFrom(payload));
  std::string hello;
  ASSERT_TRUE(any.SerializeToString(&hello));
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {hello.data(), hello.size()}));
  Protobuf::StringValue unpacked;
  ASSERT_TRUE(typed_metadata.at(ns).UnpackTo(&unpacked));
  EXPECT_EQ("hello", unpacked.value());

  // A later Any replaces the entry even when its value is empty.
  ASSERT_TRUE(any.PackFrom(Protobuf::StringValue()));
  std::string empty_value;
  ASSERT_TRUE(any.SerializeToString(&empty_value));
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {empty_value.data(), empty_value.size()}));
  EXPECT_TRUE(typed_metadata.at(ns).value().empty());

  // An empty buffer has no type URL, so it is rejected with the same warning as a buffer that
  // does not parse as a google.protobuf.Any.
  EXPECT_LOG_CONTAINS("warn", "with a buffer of 0 bytes that is not a google.protobuf.Any", {
    EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(
        filterPtr(), {ns.data(), ns.size()}, {nullptr, 0}));
  });
  const std::string invalid = hello + '\x0f';
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {invalid.data(), invalid.size()}));
  EXPECT_TRUE(typed_metadata.at(ns).Is<Protobuf::StringValue>());
  EXPECT_TRUE(typed_metadata.at(ns).value().empty());
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicTypedMetadataNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(
      static_cast<void*>(filter.get()), {"test_ns", 7}, {"", 0}));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicTypedMetadataNullNamespace) {
  Protobuf::Any any;
  ASSERT_TRUE(any.PackFrom(Protobuf::StringValue()));
  std::string serialized;
  ASSERT_TRUE(any.SerializeToString(&serialized));
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(
      filterPtr(), {nullptr, 7}, {serialized.data(), serialized.size()}));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicTypedMetadataNullValue) {
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_dynamic_typed_metadata(
      filterPtr(), {"test_ns", 7}, {nullptr, 8}));
}

// =============================================================================
// Tests for set/get dynamic_metadata_number.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetAndGetDynamicMetadataNumber) {
  envoy::config::core::v3::Metadata metadata;
  expectDynamicMetadata(metadata);
  EXPECT_CALL(callbacks_.stream_info_, setDynamicMetadata(std::string("test_ns"), testing::_));

  char ns[] = "test_ns";
  char key[] = "num_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 7};

  // Set a number value.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(filterPtr(), ns_buf,
                                                                            key_buf, 42.5);

  // Verify by reading it back.
  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      filterPtr(), ns_buf, key_buf, &result);
  EXPECT_TRUE(ok);
  EXPECT_DOUBLE_EQ(42.5, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNumberOverwrite) {
  envoy::config::core::v3::Metadata metadata;
  expectDynamicMetadata(metadata);
  EXPECT_CALL(callbacks_.stream_info_, setDynamicMetadata(std::string("test_ns"), testing::_))
      .Times(2);

  char ns[] = "test_ns";
  char key[] = "num_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 7};

  // Set initial value.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(filterPtr(), ns_buf,
                                                                            key_buf, 1.0);

  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      filterPtr(), ns_buf, key_buf, &result);
  EXPECT_TRUE(ok);
  EXPECT_DOUBLE_EQ(1.0, result);

  // Overwrite with a different value.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(filterPtr(), ns_buf,
                                                                            key_buf, -99.9);

  ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      filterPtr(), ns_buf, key_buf, &result);
  EXPECT_TRUE(ok);
  EXPECT_DOUBLE_EQ(-99.9, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNumberZero) {
  envoy::config::core::v3::Metadata metadata;
  expectDynamicMetadata(metadata);
  EXPECT_CALL(callbacks_.stream_info_, setDynamicMetadata(std::string("test_ns"), testing::_));

  char ns[] = "test_ns";
  char key[] = "zero_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 8};

  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(filterPtr(), ns_buf,
                                                                            key_buf, 0.0);

  double result = 999.0;
  bool ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      filterPtr(), ns_buf, key_buf, &result);
  EXPECT_TRUE(ok);
  EXPECT_DOUBLE_EQ(0.0, result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataNumberNamespaceNotFound) {
  envoy::config::core::v3::Metadata metadata;
  expectDynamicMetadata(metadata);

  char ns[] = "missing_ns";
  char key[] = "key1";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 10};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 4};

  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      filterPtr(), ns_buf, key_buf, &result);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataNumberKeyNotFound) {
  envoy::config::core::v3::Metadata metadata;
  (*metadata.mutable_filter_metadata())["test_ns"]
      .mutable_fields()
      ->operator[]("other_key")
      .set_number_value(123.0);

  expectDynamicMetadata(metadata);

  char ns[] = "test_ns";
  char key[] = "missing_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 11};

  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      filterPtr(), ns_buf, key_buf, &result);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataNumberWrongType) {
  envoy::config::core::v3::Metadata metadata;
  (*metadata.mutable_filter_metadata())["test_ns"]
      .mutable_fields()
      ->operator[]("key1")
      .set_string_value("not_a_number");

  expectDynamicMetadata(metadata);

  char ns[] = "test_ns";
  char key[] = "key1";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 4};

  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      filterPtr(), ns_buf, key_buf, &result);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataNumberNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char ns[] = "test_ns";
  char key[] = "key1";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 4};

  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_number(
      static_cast<void*>(filter.get()), ns_buf, key_buf, &result);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNumberNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  char ns[] = "test_ns";
  char key[] = "num_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 7};
  // Should not crash.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(
      static_cast<void*>(filter.get()), ns_buf, key_buf, 42.0);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNumberNullNamespace) {
  char key[] = "num_key";
  envoy_dynamic_module_type_module_buffer ns_buf = {nullptr, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 7};
  // Should not crash with null namespace.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(filterPtr(), ns_buf,
                                                                            key_buf, 42.0);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetDynamicMetadataNumberNullKey) {
  char ns[] = "test_ns";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {nullptr, 7};
  // Should not crash with null key.
  envoy_dynamic_module_callback_listener_filter_set_dynamic_metadata_number(filterPtr(), ns_buf,
                                                                            key_buf, 42.0);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetDynamicMetadataStringWrongTypeNumber) {
  envoy::config::core::v3::Metadata metadata;
  (*metadata.mutable_filter_metadata())["test_ns"]
      .mutable_fields()
      ->operator[]("key1")
      .set_number_value(123.0);

  expectDynamicMetadata(metadata);

  char ns[] = "test_ns";
  char key[] = "key1";
  envoy_dynamic_module_type_module_buffer ns_buf = {ns, 7};
  envoy_dynamic_module_type_module_buffer key_buf = {key, 4};
  envoy_dynamic_module_type_envoy_buffer value_out = {nullptr, 0};

  // Try to get a number value as string. It should fail.
  bool found = envoy_dynamic_module_callback_listener_filter_get_dynamic_metadata_string(
      filterPtr(), ns_buf, key_buf, &value_out);
  EXPECT_FALSE(found);
  EXPECT_EQ(nullptr, value_out.ptr);
  EXPECT_EQ(0, value_out.length);
}

// =============================================================================
// Tests for max_read_bytes.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, MaxReadBytes) {
  const size_t max_bytes =
      envoy_dynamic_module_callback_listener_filter_max_read_bytes(filterPtr());
  // The default maxReadBytes() implementation returns 0, but filters can override it.
  EXPECT_EQ(0, max_bytes);
}

// =============================================================================
// Tests for scheduler callbacks.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ListenerFilterSchedulerNewDelete) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ListenerFilterSchedulerCommit) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);

  // The dispatcher cached during `onAccept` (in SetUp) is `worker_thread_dispatcher_`.
  EXPECT_CALL(worker_thread_dispatcher_, post(_));

  envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ListenerFilterConfigSchedulerNewDelete) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  envoy_dynamic_module_callback_listener_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ListenerFilterConfigSchedulerCommit) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  // Expect the callback to be posted.
  EXPECT_CALL(main_thread_dispatcher_, post(_));

  envoy_dynamic_module_callback_listener_filter_config_scheduler_commit(scheduler, 456);

  // Clean up.
  envoy_dynamic_module_callback_listener_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetLoadShedPointWithoutProvider) {
  const std::string name = "some_point";
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_listener_filter_config_get_load_shed_point(
                         filter_config_.get(), {name.data(), name.size()}));
}

TEST(DynamicModuleListenerFilterConfigTest, GetLoadShedPoint) {
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("listener_no_op", "c"), /*do_not_close=*/false);
  ASSERT_OK(dynamic_module);
  Stats::IsolatedStoreImpl stats;
  testing::StrictMock<Upstream::MockClusterManager> cluster_manager;
  testing::StrictMock<Event::MockDispatcher> main_thread_dispatcher;
  testing::StrictMock<Server::MockOverloadManager> overload_manager;
  auto filter_config = newDynamicModuleListenerFilterConfig(
      "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager, *stats.rootScope(), main_thread_dispatcher, overload_manager);
  ASSERT_OK(filter_config);

  testing::StrictMock<Server::MockLoadShedPoint> load_shed_point;
  EXPECT_CALL(overload_manager, getLoadShedPoint(absl::string_view("some_point")))
      .WillOnce(testing::Return(&load_shed_point));
  const std::string name = "some_point";
  EXPECT_EQ(&load_shed_point,
            envoy_dynamic_module_callback_listener_filter_config_get_load_shed_point(
                filter_config.value().get(), {name.data(), name.size()}));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerCommitInvokesOnScheduled) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);

  // Capture the posted callback and invoke it to verify onScheduled is called.
  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 789);

  // Invoke the captured callback to simulate the dispatcher running the event.
  // This should call filter_->onScheduled(789), which invokes the module's on_scheduled hook.
  // Since the no_op module's on_scheduled is a no-op, we just verify it doesn't crash.
  captured_cb();

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterConfigSchedulerCommitInvokesOnScheduled) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  // Capture the posted callback and invoke it to verify onScheduled is called.
  Event::PostCb captured_cb;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_listener_filter_config_scheduler_commit(scheduler, 999);

  // Invoke the captured callback to simulate the dispatcher running the event.
  // This should call filter_config_->onScheduled(999), which invokes the module's
  // on_config_scheduled hook. Since the no_op module's hook is a no-op, we just verify it doesn't
  // crash.
  captured_cb();

  // Clean up.
  envoy_dynamic_module_callback_listener_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerCommitAfterFilterDestroyedDoesNotCrash) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);

  // Capture the posted callback.
  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 123);

  // The pending event does not keep the filter alive, and is dropped when it runs.
  std::weak_ptr<DynamicModuleListenerFilter> weak_filter = filter_;
  filter_.reset();
  EXPECT_TRUE(weak_filter.expired());
  captured_cb();

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

// The posted event locks a weak_from_this of the filter. On a make_unique-owned filter that is
// empty, so onScheduled never runs. Shared ownership delivers the event. This guards the scheduler
// half of the fix the same way the callout test guards the callout half.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SchedulerRequiresSharedOwnership) {
  // The hook is a C function pointer, so it reaches the counter through a static.
  static int hook_runs = 0;
  hook_runs = 0;
  filter_config_->on_listener_filter_scheduled_ =
      [](envoy_dynamic_module_type_listener_filter_envoy_ptr,
         envoy_dynamic_module_type_listener_filter_module_ptr, uint64_t) { ++hook_runs; };
  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  auto unique_filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  unique_filter->onAccept(callbacks_);
  auto* unique_scheduler =
      envoy_dynamic_module_callback_listener_filter_scheduler_new(unique_filter.get());
  envoy_dynamic_module_callback_listener_filter_scheduler_commit(unique_scheduler, 1);
  ASSERT_TRUE(captured_cb);
  captured_cb();
  EXPECT_EQ(0, hook_runs);
  envoy_dynamic_module_callback_listener_filter_scheduler_delete(unique_scheduler);

  auto shared_filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  shared_filter->onAccept(callbacks_);
  auto* shared_scheduler =
      envoy_dynamic_module_callback_listener_filter_scheduler_new(shared_filter.get());
  envoy_dynamic_module_callback_listener_filter_scheduler_commit(shared_scheduler, 1);
  captured_cb();
  EXPECT_EQ(1, hook_runs);
  envoy_dynamic_module_callback_listener_filter_scheduler_delete(shared_scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerDoesNotExtendFilterLifetime) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());
  std::weak_ptr<DynamicModuleListenerFilter> weak_filter = filter_;

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });
  std::thread module_thread(
      [&]() { envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 7); });
  module_thread.join();
  ASSERT_TRUE(captured_cb);

  // The filter is destroyed on this thread as soon as its last reference is dropped.
  filter_.reset();
  EXPECT_TRUE(weak_filter.expired());

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 8);
  captured_cb();

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerCommitRacesFilterDestruction) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());

  absl::Mutex mutex;
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb cb) {
    absl::MutexLock lock(mutex);
    posted.push_back(std::move(cb));
  });
  std::atomic<bool> started{false};
  std::thread module_thread([&]() {
    for (uint64_t i = 0; i < 1000; ++i) {
      envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, i);
      started.store(true);
    }
  });
  while (!started.load()) {
  }
  filter_.reset();
  module_thread.join();
  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);

  // Every event posted before the filter was destroyed is dropped when it runs.
  absl::MutexLock lock(mutex);
  for (Event::PostCb& cb : posted) {
    cb();
  }
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterConfigSchedulerCommitAfterConfigDestroyedDoesNotCrash) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  // Capture the posted callback.
  Event::PostCb captured_cb;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_listener_filter_config_scheduler_commit(scheduler, 456);

  // The pending event does not keep the config alive, and is dropped when it runs.
  std::weak_ptr<DynamicModuleListenerFilterConfig> weak_config = filter_config_;
  filter_.reset();
  filter_config_.reset();
  EXPECT_TRUE(weak_config.expired());
  EXPECT_CALL(main_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_listener_filter_config_scheduler_commit(scheduler, 457);
  captured_cb();

  // Clean up.
  envoy_dynamic_module_callback_listener_filter_config_scheduler_delete(scheduler);
}

// Verifies that `commit` is a no-op when `onAccept` has not yet wired callbacks and no dispatcher
// has been cached.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerCommitBeforeOnAcceptIsNoOp) {
  auto fresh_filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(
      static_cast<void*>(fresh_filter.get()));
  ASSERT_NE(nullptr, scheduler);

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerCreatedBeforeOnAcceptPostsAfterAccept) {
  auto fresh_filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  EXPECT_EQ(nullptr, fresh_filter->schedulerTargetForTest());
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(
      static_cast<void*>(fresh_filter.get()));
  EXPECT_NE(nullptr, fresh_filter->schedulerTargetForTest());
  fresh_filter->onAccept(callbacks_);

  EXPECT_CALL(worker_thread_dispatcher_, post(_));
  envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 123);

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

// Verifies `commit()` from a foreign thread before destroy posts via the cached dispatcher.
// Run under `--config=tsan` to confirm no data race on `callbacks_`.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerCommitFromForeignThreadBeforeDestroyPosts) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  std::thread foreign(
      [&]() { envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 42); });
  foreign.join();

  ASSERT_TRUE(captured_cb);
  captured_cb();

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

// Verifies `commit()` from a foreign thread after the filter is destroyed is a safe no-op.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterSchedulerCommitFromForeignThreadAfterDestroyIsNoOp) {
  auto* scheduler = envoy_dynamic_module_callback_listener_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  filter_.reset();

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);

  std::thread foreign(
      [&]() { envoy_dynamic_module_callback_listener_filter_scheduler_commit(scheduler, 999); });
  foreign.join();

  envoy_dynamic_module_callback_listener_filter_scheduler_delete(scheduler);
}

// =============================================================================
// Tests for socket option callbacks.
// =============================================================================

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketFdSuccess) {
  NiceMock<Network::MockIoHandle> io_handle;
  EXPECT_CALL(callbacks_.socket_, ioHandle()).WillOnce(testing::ReturnRef(io_handle));
  EXPECT_CALL(io_handle, fdDoNotUse()).WillOnce(testing::Return(42));

  int64_t fd = envoy_dynamic_module_callback_listener_filter_get_socket_fd(filterPtr());
  EXPECT_EQ(42, fd);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketFdNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);
  // Callbacks not set.

  int64_t fd =
      envoy_dynamic_module_callback_listener_filter_get_socket_fd(static_cast<void*>(filter.get()));
  EXPECT_EQ(-1, fd);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetSocketOptionIntSuccess) {
  Api::SysCallIntResult success_result{0, 0};
  EXPECT_CALL(callbacks_.socket_, setSocketOption(1, 2, testing::_, sizeof(int)))
      .WillOnce(testing::Return(success_result));

  bool result =
      envoy_dynamic_module_callback_listener_filter_set_socket_option_int(filterPtr(), 1, 2, 123);
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetSocketOptionIntFailure) {
  Api::SysCallIntResult fail_result{-1, EINVAL};
  EXPECT_CALL(callbacks_.socket_, setSocketOption(1, 2, testing::_, sizeof(int)))
      .WillOnce(testing::Return(fail_result));

  bool result =
      envoy_dynamic_module_callback_listener_filter_set_socket_option_int(filterPtr(), 1, 2, 123);
  EXPECT_FALSE(result);
}

// A level, name, or value outside the int range is rejected before the socket is touched, so a
// truncated option is never applied or read.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SocketOptionRejectsOutOfRange) {
  EXPECT_CALL(callbacks_.socket_, setSocketOption(testing::_, testing::_, testing::_, testing::_))
      .Times(0);
  EXPECT_CALL(callbacks_.socket_, getSocketOption(testing::_, testing::_, testing::_, testing::_))
      .Times(0);
  const int64_t too_large = static_cast<int64_t>(std::numeric_limits<int>::max()) + 1;
  const int64_t too_small = static_cast<int64_t>(std::numeric_limits<int>::min()) - 1;

  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_socket_option_int(
      filterPtr(), too_large, 2, 123));
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_socket_option_int(filterPtr(), 1,
                                                                                   2, too_large));

  char bytes[] = "x";
  envoy_dynamic_module_type_module_buffer bytes_buf = {bytes, 1};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_set_socket_option_bytes(
      filterPtr(), too_small, 2, bytes_buf));

  int64_t int_out = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_socket_option_int(
      filterPtr(), too_large, 2, &int_out));

  char buf[8];
  size_t actual = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_socket_option_bytes(
      filterPtr(), 1, too_large, buf, sizeof(buf), &actual));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetSocketOptionIntNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);
  // Callbacks not set.

  bool result = envoy_dynamic_module_callback_listener_filter_set_socket_option_int(
      static_cast<void*>(filter.get()), 1, 2, 123);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetSocketOptionBytesSuccess) {
  Api::SysCallIntResult success_result{0, 0};
  EXPECT_CALL(callbacks_.socket_, setSocketOption(1, 2, testing::_, 5))
      .WillOnce(testing::Return(success_result));

  char value[] = "hello";
  envoy_dynamic_module_type_module_buffer value_buf = {value, 5};
  bool result = envoy_dynamic_module_callback_listener_filter_set_socket_option_bytes(
      filterPtr(), 1, 2, value_buf);
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetSocketOptionBytesFailure) {
  Api::SysCallIntResult fail_result{-1, EINVAL};
  EXPECT_CALL(callbacks_.socket_, setSocketOption(1, 2, testing::_, 5))
      .WillOnce(testing::Return(fail_result));

  char value[] = "hello";
  envoy_dynamic_module_type_module_buffer value_buf = {value, 5};
  bool result = envoy_dynamic_module_callback_listener_filter_set_socket_option_bytes(
      filterPtr(), 1, 2, value_buf);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetSocketOptionBytesNullValue) {
  envoy_dynamic_module_type_module_buffer value_buf = {nullptr, 5};
  bool result = envoy_dynamic_module_callback_listener_filter_set_socket_option_bytes(
      filterPtr(), 1, 2, value_buf);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, SetSocketOptionBytesNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);
  // Callbacks not set.

  char value[] = "hello";
  envoy_dynamic_module_type_module_buffer value_buf = {value, 5};
  bool result = envoy_dynamic_module_callback_listener_filter_set_socket_option_bytes(
      static_cast<void*>(filter.get()), 1, 2, value_buf);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionIntSuccess) {
  Api::SysCallIntResult success_result{0, 0};
  EXPECT_CALL(callbacks_.socket_, getSocketOption(1, 2, testing::_, testing::_))
      .WillOnce(
          testing::DoAll(testing::WithArg<2>([](void* optval) { *static_cast<int*>(optval) = 42; }),
                         testing::Return(success_result)));

  int64_t value_out = 0;
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_int(filterPtr(), 1,
                                                                                    2, &value_out);
  EXPECT_TRUE(result);
  EXPECT_EQ(42, value_out);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionIntFailure) {
  Api::SysCallIntResult fail_result{-1, ENOPROTOOPT};
  EXPECT_CALL(callbacks_.socket_, getSocketOption(1, 2, testing::_, testing::_))
      .WillOnce(testing::Return(fail_result));

  int64_t value_out = 0;
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_int(filterPtr(), 1,
                                                                                    2, &value_out);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionIntNullOut) {
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_int(filterPtr(), 1,
                                                                                    2, nullptr);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionIntNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);
  // Callbacks not set.

  int64_t value_out = 0;
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_int(
      static_cast<void*>(filter.get()), 1, 2, &value_out);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionBytesSuccess) {
  Api::SysCallIntResult success_result{0, 0};
  EXPECT_CALL(callbacks_.socket_, getSocketOption(1, 2, testing::_, testing::_))
      .WillOnce(testing::DoAll(
          [](int, int, void* optval, socklen_t* optlen) {
            const char* data = "test";
            memcpy(optval, data, 4);
            *optlen = 4;
          },
          testing::Return(success_result)));

  char buffer[16] = {0};
  size_t actual_size = 0;
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_bytes(
      filterPtr(), 1, 2, buffer, sizeof(buffer), &actual_size);
  EXPECT_TRUE(result);
  EXPECT_EQ(4, actual_size);
  EXPECT_EQ("test", std::string(buffer, actual_size));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionBytesFailure) {
  Api::SysCallIntResult fail_result{-1, ENOPROTOOPT};
  EXPECT_CALL(callbacks_.socket_, getSocketOption(1, 2, testing::_, testing::_))
      .WillOnce(testing::Return(fail_result));

  char buffer[16] = {0};
  size_t actual_size = 0;
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_bytes(
      filterPtr(), 1, 2, buffer, sizeof(buffer), &actual_size);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionBytesNullBuffer) {
  size_t actual_size = 0;
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_bytes(
      filterPtr(), 1, 2, nullptr, 16, &actual_size);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionBytesNullActualSize) {
  char buffer[16] = {0};
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_bytes(
      filterPtr(), 1, 2, buffer, sizeof(buffer), nullptr);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetSocketOptionBytesNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);
  // Callbacks not set.

  char buffer[16] = {0};
  size_t actual_size = 0;
  bool result = envoy_dynamic_module_callback_listener_filter_get_socket_option_bytes(
      static_cast<void*>(filter.get()), 1, 2, buffer, sizeof(buffer), &actual_size);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetWorkerIndex) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);
  // Callbacks not set.

  uint32_t worker_index =
      envoy_dynamic_module_callback_listener_filter_get_worker_index(filterPtr());
  EXPECT_EQ(0u, worker_index);
}

// =============================================================================
// Tests for HTTP callouts.
// =============================================================================

class DynamicModuleListenerFilterHttpCalloutTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("listener_no_op", "c"), false);
    EXPECT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleListenerFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    EXPECT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
    // Re-open stat creation so tests can call `define_*` from the test thread.
    filter_config_->stat_creation_frozen_ = false;

    ON_CALL(callbacks_, dispatcher()).WillByDefault(testing::ReturnRef(worker_thread_dispatcher_));

    filter_ = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
    filter_->onAccept(callbacks_);
  }

  void TearDown() override { filter_.reset(); }

  void* filterPtr() { return static_cast<void*>(filter_.get()); }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  DynamicModuleListenerFilterConfigSharedPtr filter_config_;
  std::shared_ptr<DynamicModuleListenerFilter> filter_;
  NiceMock<Network::MockListenerFilterCallbacks> callbacks_;
  NiceMock<Event::MockDispatcher> worker_thread_dispatcher_{"worker_0"};
};

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, SendHttpCalloutClusterNotFound) {
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("nonexistent_cluster"))
      .WillOnce(testing::Return(nullptr));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"nonexistent_cluster", 19}, headers.data(), headers.size(),
      {nullptr, 0}, 5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound, result);
  EXPECT_EQ(0, callout_id);
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, SendHttpCalloutMissingRequiredHeaders) {
  uint64_t callout_id = 0;
  // Missing :method header.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders, result);
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, SendHttpCalloutCannotCreateRequest) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::Return(nullptr));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest, result);
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, SendHttpCalloutSuccess) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::Return(&request));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "POST", .value_length = 4},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/api/v1/data", .value_length = 12},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "api.example.com", .value_length = 15},
      {.key_ptr = "content-type",
       .key_length = 12,
       .value_ptr = "application/json",
       .value_length = 16},
  };

  const char* body_data = R"({"key": "value"})";
  envoy_dynamic_module_type_module_buffer body = {body_data, strlen(body_data)};

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), body, 5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_GT(callout_id, 0);

  EXPECT_CALL(request, cancel());
  filter_.reset();
}

// sendHttpCallout calls shared_from_this. On a make_unique-owned filter that throws
// std::bad_weak_ptr. Under shared ownership the call proceeds and returns CannotCreateRequest. The
// integration test guards the production factory wiring.
TEST_F(DynamicModuleListenerFilterHttpCalloutTest, HttpCalloutRequiresSharedOwnership) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  ON_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillByDefault(testing::Return(&cluster));
  ON_CALL(cluster, httpAsyncClient()).WillByDefault(testing::ReturnRef(async_client));
  ON_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillByDefault(testing::Return(nullptr));

  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };
  uint64_t callout_id = 0;

  auto unique_filter = std::make_unique<DynamicModuleListenerFilter>(filter_config_);
  unique_filter->onAccept(callbacks_);
  EXPECT_THROW(envoy_dynamic_module_callback_listener_filter_http_callout(
                   unique_filter.get(), &callout_id, {"test_cluster", 12}, headers.data(),
                   headers.size(), {nullptr, 0}, 5000),
               std::bad_weak_ptr);

  auto shared_filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  shared_filter->onAccept(callbacks_);
  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest,
            envoy_dynamic_module_callback_listener_filter_http_callout(
                shared_filter.get(), &callout_id, {"test_cluster", 12}, headers.data(),
                headers.size(), {nullptr, 0}, 5000));
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, SendHttpCalloutSuccessWithCallback) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_GT(callout_id, 0);
  EXPECT_NE(nullptr, captured_callback);

  // Simulate a successful response.
  Http::ResponseMessagePtr response =
      std::make_unique<Http::ResponseMessageImpl>(Http::ResponseHeaderMapImpl::create());
  response->headers().setStatus(200);
  response->body().add("response body");
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onSuccess(request, std::move(response));

  filter_.reset();
}

// A continue from the callout completion runs at once, since the socket is not inside one of its
// hooks. With the last filter it moves the socket to the new connection, so a callback after it in
// the same hook must not reach the socket.
TEST_F(DynamicModuleListenerFilterHttpCalloutTest, ContinueFromCalloutDoneDropsCallbacks) {
  filter_config_->on_listener_filter_http_callout_done_ = onCalloutDoneContinueThenRead;
  g_hook_ran = false;
  g_remote_address_found_after_continue = true;
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  callbacks_.socket_.connection_info_provider_ =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);
  bool socket_moved = false;
  ON_CALL(callbacks_, continueFilterChain(_)).WillByDefault([&](bool) { socket_moved = true; });
  ON_CALL(callbacks_, socket()).WillByDefault([&]() -> Network::ConnectionSocket& {
    EXPECT_FALSE(socket_moved) << "the socket was used after the continue moved it";
    return callbacks_.socket_;
  });

  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };
  ASSERT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
            envoy_dynamic_module_callback_listener_filter_http_callout(
                filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(),
                {nullptr, 0}, 5000));
  ASSERT_NE(nullptr, captured_callback);

  Http::ResponseMessagePtr response =
      std::make_unique<Http::ResponseMessageImpl>(Http::ResponseHeaderMapImpl::create());
  response->headers().setStatus(200);
  EXPECT_CALL(callbacks_, continueFilterChain(true));
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onSuccess(request, std::move(response));

  EXPECT_TRUE(g_hook_ran);
  EXPECT_FALSE(g_remote_address_found_after_continue);
  EXPECT_TRUE(socket_moved);
  EXPECT_EQ(nullptr, filter_->callbacks());

  filter_.reset();
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, SendHttpCalloutFailureReset) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_NE(nullptr, captured_callback);

  // Simulate a failure with Reset reason.
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onFailure(request, Http::AsyncClient::FailureReason::Reset);

  filter_.reset();
}

namespace {

size_t g_http_callout_done_calls = 0;
uint64_t g_last_http_callout_id = 0;
envoy_dynamic_module_type_http_callout_result g_last_http_callout_result{};

void testOnHttpCalloutDone(envoy_dynamic_module_type_listener_filter_envoy_ptr,
                           envoy_dynamic_module_type_listener_filter_module_ptr,
                           uint64_t callout_id,
                           envoy_dynamic_module_type_http_callout_result result,
                           envoy_dynamic_module_type_envoy_http_header*, size_t,
                           envoy_dynamic_module_type_envoy_buffer*, size_t) {
  g_http_callout_done_calls++;
  g_last_http_callout_id = callout_id;
  g_last_http_callout_result = result;
}

} // namespace

// A callout failure reaches the module from a posted callback, which does nothing once the filter
// is gone.
TEST_F(DynamicModuleListenerFilterHttpCalloutTest, SendHttpCalloutFailureIsPosted) {
  filter_config_->on_listener_filter_http_callout_done_ = testOnHttpCalloutDone;
  g_http_callout_done_calls = 0;
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillRepeatedly(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillRepeatedly(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillRepeatedly(
          testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                           captured_callback = &cb;
                         }),
                         testing::Return(&request)));
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };
  for (const bool destroy_filter : {false, true}) {
    uint64_t callout_id = 0;
    EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
              envoy_dynamic_module_callback_listener_filter_http_callout(
                  filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(),
                  {nullptr, 0}, 5000));
    ASSERT_NE(nullptr, captured_callback);

    Event::PostCb posted_cb;
    EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
        ->onFailure(request, Http::AsyncClient::FailureReason::Reset);
    ASSERT_NE(nullptr, posted_cb);
    if (destroy_filter) {
      filter_.reset();
    }
    EXPECT_EQ(0, g_http_callout_done_calls);
    posted_cb();
    EXPECT_EQ(destroy_filter ? 0 : 1, g_http_callout_done_calls);
    if (!destroy_filter) {
      EXPECT_EQ(callout_id, g_last_http_callout_id);
      EXPECT_EQ(envoy_dynamic_module_type_http_callout_result_Reset, g_last_http_callout_result);
    }
    g_http_callout_done_calls = 0;
  }
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest,
       SendHttpCalloutFailureExceedResponseBufferLimit) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_NE(nullptr, captured_callback);

  // Simulate a failure with ExceedResponseBufferLimit reason.
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onFailure(request, Http::AsyncClient::FailureReason::ExceedResponseBufferLimit);

  filter_.reset();
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, OnBeforeFinalizeUpstreamSpanNoop) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  ASSERT_NE(nullptr, captured_callback);

  // No-op path: should be safe to call and not crash.
  Envoy::Tracing::MockSpan span;
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onBeforeFinalizeUpstreamSpan(span, nullptr);

  EXPECT_CALL(request, cancel());
  filter_.reset();
}

TEST_F(DynamicModuleListenerFilterHttpCalloutTest, FilterDestructionCancelsPendingCallouts) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::Return(&request));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);

  EXPECT_CALL(request, cancel());
  // Destroy the filter. This should cancel all pending callouts.
  filter_.reset();
}

// Verifies that `onSuccess` is a safe no-op when `on_listener_filter_http_callout_done_` is null.
TEST_F(DynamicModuleListenerFilterHttpCalloutTest, HttpCalloutOnSuccessWithoutCalloutDoneHook) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);
  ASSERT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  ASSERT_NE(nullptr, captured_callback);

  filter_config_->on_listener_filter_http_callout_done_ = nullptr;

  Http::ResponseMessagePtr response =
      std::make_unique<Http::ResponseMessageImpl>(Http::ResponseHeaderMapImpl::create());
  response->headers().setStatus(200);
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onSuccess(request, std::move(response));
}

// Verifies that `onFailure` is a safe no-op when `on_listener_filter_http_callout_done_` is null,
// exercising the `ExceedResponseBufferLimit` path of the reason switch.
TEST_F(DynamicModuleListenerFilterHttpCalloutTest, HttpCalloutOnFailureWithoutCalloutDoneHook) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_listener_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);
  ASSERT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  ASSERT_NE(nullptr, captured_callback);

  filter_config_->on_listener_filter_http_callout_done_ = nullptr;

  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onFailure(request, Http::AsyncClient::FailureReason::ExceedResponseBufferLimit);
}

// Verifies that `onScheduled` is a safe no-op when `in_module_filter_` is null.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterOnScheduledWithoutInModuleFilterIsNoOp) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onScheduled(42);
}

// Verifies that `DynamicModuleListenerFilterConfig::onScheduled` is a safe no-op when
// `on_listener_filter_config_scheduled_` is null.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       ListenerFilterConfigOnScheduledWithoutHookIsNoOp) {
  filter_config_->on_listener_filter_config_scheduled_ = nullptr;
  filter_config_->onScheduled(42);
}

// Verifies the factory auto-freezes stat creation so `define_*` returns `Frozen` after init.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, MetricsFrozenAfterInit) {
  filter_config_->stat_creation_frozen_ = true;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("frozen_counter"), 14};
  size_t out_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_listener_filter_config_define_counter(
                static_cast<void*>(filter_config_.get()), name, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_listener_filter_config_define_gauge(
                static_cast<void*>(filter_config_.get()), name, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_listener_filter_config_define_histogram(
                static_cast<void*>(filter_config_.get()), name, &out_id));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, PerFilterStatsOperateOnDefinedMetrics) {
  void* config = static_cast<void*>(filter_config_.get());

  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {const_cast<char*>("filter_counter"), 14};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_counter(
                config, counter_name, &counter_id));
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer gauge_name = {const_cast<char*>("filter_gauge"), 12};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_gauge(config, gauge_name,
                                                                              &gauge_id));
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer histogram_name = {const_cast<char*>("filter_histogram"),
                                                            16};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_histogram(
                config, histogram_name, &histogram_id));

  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_listener_filter_increment_counter(filterPtr(), counter_id, 7));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_set_gauge(filterPtr(), gauge_id, 100));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_listener_filter_increment_gauge(filterPtr(), gauge_id, 10));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_listener_filter_decrement_gauge(filterPtr(), gauge_id, 5));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_record_histogram_value(filterPtr(),
                                                                                 histogram_id, 42));

  EXPECT_EQ(7, stats_.counterFromString("dynamicmodulescustom.filter_counter").value());
  EXPECT_EQ(105, stats_
                     .gaugeFromString("dynamicmodulescustom.filter_gauge",
                                      Stats::Gauge::ImportMode::Accumulate)
                     .value());
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest,
       PerFilterStatsReturnMetricNotFoundForUnknownIds) {
  const size_t unknown_metric_id = 9999;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_increment_counter(filterPtr(),
                                                                            unknown_metric_id, 1));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_MetricNotFound,
      envoy_dynamic_module_callback_listener_filter_set_gauge(filterPtr(), unknown_metric_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_increment_gauge(filterPtr(),
                                                                          unknown_metric_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_decrement_gauge(filterPtr(),
                                                                          unknown_metric_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_record_histogram_value(
                filterPtr(), unknown_metric_id, 1));
}

// Verifies metrics can be operated from the filter config context (outside the connection
// lifecycle), mirroring the per-filter operate callbacks.
TEST_F(DynamicModuleListenerFilterAbiCallbackTest, ConfigStatsOperate) {
  void* config = static_cast<void*>(filter_config_.get());

  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {const_cast<char*>("cfg_counter"), 11};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_counter(
                config, counter_name, &counter_id));
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer gauge_name = {const_cast<char*>("cfg_gauge"), 9};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_gauge(config, gauge_name,
                                                                              &gauge_id));
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer histogram_name = {const_cast<char*>("cfg_histogram"), 13};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_define_histogram(
                config, histogram_name, &histogram_id));

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_increment_counter(config,
                                                                                   counter_id, 7));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_listener_filter_config_increment_gauge(config, gauge_id, 10));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_listener_filter_config_decrement_gauge(config, gauge_id, 3));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_record_histogram_value(
                config, histogram_id, 42));

  EXPECT_EQ(7, stats_.counterFromString("dynamicmodulescustom.cfg_counter").value());
  EXPECT_EQ(
      7,
      stats_.gaugeFromString("dynamicmodulescustom.cfg_gauge", Stats::Gauge::ImportMode::Accumulate)
          .value());

  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_listener_filter_config_set_gauge(config, gauge_id, 100));
  EXPECT_EQ(
      100,
      stats_.gaugeFromString("dynamicmodulescustom.cfg_gauge", Stats::Gauge::ImportMode::Accumulate)
          .value());

  const size_t invalid_id = 9999;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_config_increment_counter(config,
                                                                                   invalid_id, 1));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_MetricNotFound,
      envoy_dynamic_module_callback_listener_filter_config_increment_gauge(config, invalid_id, 1));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_MetricNotFound,
      envoy_dynamic_module_callback_listener_filter_config_decrement_gauge(config, invalid_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_config_set_gauge(config, invalid_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_listener_filter_config_record_histogram_value(
                config, invalid_id, 1));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAttributeInt) {
  const uint64_t response_flags = (1ULL << 1) | (1ULL << 26);
  EXPECT_CALL(callbacks_.stream_info_, legacyResponseFlags())
      .WillRepeatedly(testing::Return(response_flags));
  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_attribute_int(
      filterPtr(), envoy_dynamic_module_type_attribute_id_ResponseFlags, &result));
  EXPECT_EQ(response_flags, result);

  // A request attribute that is not backed by stream info returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_attribute_int(
      filterPtr(), envoy_dynamic_module_type_attribute_id_RequestSize, &result));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAttributeBool) {
  EXPECT_CALL(callbacks_.stream_info_, healthCheck()).WillRepeatedly(testing::Return(true));
  bool result = false;
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_attribute_bool(
      filterPtr(), envoy_dynamic_module_type_attribute_id_HealthCheck, &result));
  EXPECT_TRUE(result);

  // An unsupported bool attribute returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_attribute_bool(
      filterPtr(), envoy_dynamic_module_type_attribute_id_RequestPath, &result));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAttributeString) {
  const std::optional<std::string> details = "via_upstream";
  EXPECT_CALL(callbacks_.stream_info_, responseCodeDetails())
      .WillRepeatedly(testing::ReturnRef(details));
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_ResponseCodeDetails, &result));
  EXPECT_EQ("via_upstream", std::string(result.ptr, result.length));

  // An int attribute requested as string returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_ResponseFlags, &result));
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAttributeXdsListenerValues) {
  auto listener_info = std::make_shared<NiceMock<Network::MockListenerInfo>>();
  ON_CALL(*listener_info, direction())
      .WillByDefault(testing::Return(envoy::config::core::v3::INBOUND));
  callbacks_.stream_info_.downstream_connection_info_provider_->setListenerInfo(listener_info);
  auto filter_chain_info = std::make_shared<NiceMock<Network::MockFilterChainInfo>>();
  filter_chain_info->filter_chain_name_ = "listener_filter_chain";
  callbacks_.stream_info_.downstream_connection_info_provider_->setFilterChainInfo(
      filter_chain_info);

  uint64_t int_result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_attribute_int(
      filterPtr(), envoy_dynamic_module_type_attribute_id_XdsListenerDirection, &int_result));
  EXPECT_EQ(static_cast<uint64_t>(envoy::config::core::v3::INBOUND), int_result);
  envoy_dynamic_module_type_envoy_buffer string_result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_XdsFilterChainName, &string_result));
  EXPECT_EQ("listener_filter_chain", absl::string_view(string_result.ptr, string_result.length));
  callbacks_.stream_info_.downstream_connection_info_provider_->setFilterChainInfo(nullptr);
  EXPECT_TRUE(envoy_dynamic_module_callback_listener_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_XdsFilterChainName, &string_result));
  EXPECT_EQ(0, string_result.length);
}

TEST_F(DynamicModuleListenerFilterAbiCallbackTest, GetAttributeNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleListenerFilter>(filter_config_);
  filter->onAccept(callbacks_);
  filter->setCallbacksForTest(nullptr);

  envoy_dynamic_module_type_envoy_buffer str_result = {nullptr, 0};
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_attribute_string(
      static_cast<void*>(filter.get()), envoy_dynamic_module_type_attribute_id_ResponseCodeDetails,
      &str_result));
  uint64_t int_result = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_attribute_int(
      static_cast<void*>(filter.get()), envoy_dynamic_module_type_attribute_id_ResponseFlags,
      &int_result));
  bool bool_result = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_listener_filter_get_attribute_bool(
      static_cast<void*>(filter.get()), envoy_dynamic_module_type_attribute_id_HealthCheck,
      &bool_result));
}

} // namespace ListenerFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
