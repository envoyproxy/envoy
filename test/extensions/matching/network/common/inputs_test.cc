#include <cstdint>

#include "envoy/http/filter.h"

#include "source/common/http/matching/data_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/matching/data_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/matching/network/application_protocol/config.h"
#include "source/extensions/matching/network/common/inputs.h"

#include "test/mocks/network/mocks.h"

namespace Envoy {
namespace Network {
namespace Matching {

TEST(MatchingData, DestinationIPInput) {
  DestinationIPInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    socket.connection_info_provider_->setLocalAddress(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "127.0.0.1");
  }

  {
    socket.connection_info_provider_->setLocalAddress(
        *Network::Address::PipeInstance::create("/pipe/path"));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, HttpDestinationIPInput) {
  auto connection_info_provider = std::make_shared<Network::ConnectionInfoSetterImpl>(
      std::make_shared<Address::Ipv4Instance>("127.0.0.1", 8080),
      std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9090));
  connection_info_provider->setDirectRemoteAddressForTest(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.2", 8081));
  auto host = "example.com";
  connection_info_provider->setRequestedServerName(host);
  StreamInfo::StreamInfoImpl stream_info(
      Http::Protocol::Http2, Event::GlobalTimeSystem().timeSystem(), connection_info_provider,
      StreamInfo::FilterState::LifeSpan::FilterChain);
  Http::Matching::HttpMatchingDataImpl data(stream_info);
  {
    DestinationIPInput<Http::HttpMatchingData> input;
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "127.0.0.1");
  }
  {
    DestinationPortInput<Http::HttpMatchingData> input;
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "8080");
  }
  {
    SourceIPInput<Http::HttpMatchingData> input;
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "10.0.0.1");
  }
  {
    SourcePortInput<Http::HttpMatchingData> input;
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "9090");
  }
  {
    DirectSourceIPInput<Http::HttpMatchingData> input;
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "127.0.0.2");
  }
  {
    ServerNameInput<Http::HttpMatchingData> input;
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), host);
  }

  connection_info_provider->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8081));
  {
    SourceTypeInput<Http::HttpMatchingData> input;
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "local");
  }
}

TEST(MatchingData, DestinationPortInput) {
  DestinationPortInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    socket.connection_info_provider_->setLocalAddress(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "8080");
  }

  {
    socket.connection_info_provider_->setLocalAddress(
        *Network::Address::PipeInstance::create("/pipe/path"));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, SourceIPInput) {
  SourceIPInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    socket.connection_info_provider_->setRemoteAddress(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "127.0.0.1");
  }

  {
    socket.connection_info_provider_->setRemoteAddress(
        *Network::Address::PipeInstance::create("/pipe/path"));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, SourcePortInput) {
  SourcePortInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    socket.connection_info_provider_->setRemoteAddress(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "8080");
  }

  {
    socket.connection_info_provider_->setRemoteAddress(
        *Network::Address::PipeInstance::create("/pipe/path"));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, DirectSourceIPInput) {
  DirectSourceIPInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    socket.connection_info_provider_->setDirectRemoteAddressForTest(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "127.0.0.1");
  }

  {
    socket.connection_info_provider_->setDirectRemoteAddressForTest(
        *Network::Address::PipeInstance::create("/pipe/path"));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, SourceTypeInput) {
  SourceTypeInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    socket.connection_info_provider_->setRemoteAddress(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "local");
  }

  {
    socket.connection_info_provider_->setRemoteAddress(
        std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, ServerNameInput) {
  ServerNameInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  {
    const auto host = "example.com";
    socket.connection_info_provider_->setRequestedServerName(host);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), host);
  }
}

TEST(MatchingData, TransportProtocolInput) {
  TransportProtocolInput input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    EXPECT_CALL(socket, detectedTransportProtocol).WillOnce(testing::Return(""));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  {
    const auto protocol = "tls";
    EXPECT_CALL(socket, detectedTransportProtocol).WillOnce(testing::Return(protocol));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), protocol);
  }
}

TEST(MatchingData, ApplicationProtocolInput) {
  ApplicationProtocolInput input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    std::vector<std::string> protocols = {};
    EXPECT_CALL(socket, requestedApplicationProtocols).WillOnce(testing::ReturnRef(protocols));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  {
    std::vector<std::string> protocols = {"h2c"};
    EXPECT_CALL(socket, requestedApplicationProtocols).WillOnce(testing::ReturnRef(protocols));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "'h2c'");
  }

  {
    std::vector<std::string> protocols = {"h2", "http/1.1"};
    EXPECT_CALL(socket, requestedApplicationProtocols).WillOnce(testing::ReturnRef(protocols));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "'h2','http/1.1'");
  }
}

TEST(MatchingData, FilterStateInput) {
  std::string key = "filter_state_key";
  FilterStateInput<MatchingData> input(key);

  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  filter_state.setData("unknown_key", std::make_shared<Router::StringAccessorImpl>("some_value"),
                       StreamInfo::FilterState::LifeSpan::Connection);

  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  std::string value = "filter_state_value";
  filter_state.setData(key, std::make_shared<Router::StringAccessorImpl>(value),
                       StreamInfo::FilterState::LifeSpan::Connection);

  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), value);
  }
}

// Helper filter state object that supports field access for testing FilterStateInput with field.
class TestFieldFilterStateObject : public StreamInfo::FilterState::Object {
public:
  TestFieldFilterStateObject(const absl::flat_hash_map<std::string, std::string>& fields)
      : fields_(fields) {}

  bool hasFieldSupport() const override { return true; }

  FieldType getField(absl::string_view field_name) const override {
    auto it = fields_.find(std::string(field_name));
    if (it != fields_.end()) {
      return absl::string_view(it->second);
    }
    return absl::monostate{};
  }

  std::optional<std::string> serializeAsString() const override {
    return "serialized_whole_object";
  }

private:
  absl::flat_hash_map<std::string, std::string> fields_;
};

TEST(MatchingData, FilterStateInputWithField) {
  std::string key = "composite_state";
  std::string field = "my_field";
  FilterStateInput<MatchingData> input(key, field);

  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  // No filter state object set — should return monostate.
  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  // Set a filter state object with field support.
  filter_state.setData(
      key,
      std::make_shared<TestFieldFilterStateObject>(absl::flat_hash_map<std::string, std::string>{
          {"my_field", "field_value"}, {"other_field", "other_value"}}),
      StreamInfo::FilterState::LifeSpan::Connection);

  // Should return the specific field value, not the serialized whole object.
  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "field_value");
  }

  // Access a different field via a different input instance.
  {
    FilterStateInput<MatchingData> other_input(key, "other_field");
    const auto result = other_input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "other_value");
  }

  // Access a non-existent field — should return monostate.
  {
    FilterStateInput<MatchingData> missing_input(key, "nonexistent");
    const auto result = missing_input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, FilterStateInputWithFieldFallbackToSerialize) {
  // When field is specified but the object does NOT support field access,
  // it should fall back to serializeAsString().
  std::string key = "string_state";
  std::string field = "some_field";
  FilterStateInput<MatchingData> input(key, field);

  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  // StringAccessorImpl does NOT support field access.
  filter_state.setData(key, std::make_shared<Router::StringAccessorImpl>("plain_value"),
                       StreamInfo::FilterState::LifeSpan::Connection);

  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    // Falls back to serializeAsString() since object doesn't support field access.
    EXPECT_EQ(result.stringData().value(), "plain_value");
  }
}

TEST(MatchingData, FilterStateInputWithoutFieldUsesSerialize) {
  // When no field is specified, should always use serializeAsString() even if object
  // supports field access.
  std::string key = "composite_state";
  FilterStateInput<MatchingData> input(key); // No field.

  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  filter_state.setData(
      key,
      std::make_shared<TestFieldFilterStateObject>(
          absl::flat_hash_map<std::string, std::string>{{"my_field", "field_value"}}),
      StreamInfo::FilterState::LifeSpan::Connection);

  {
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    // Should return serialized whole object, not a field value.
    EXPECT_EQ(result.stringData().value(), "serialized_whole_object");
  }
}

TEST(UdpMatchingData, UdpDestinationIPInput) {
  DestinationIPInput<UdpMatchingData> input;
  const Address::Ipv4Instance ip("127.0.0.1", 8080);
  const auto pipe = *Address::PipeInstance::create("/pipe/path");

  {
    UdpMatchingDataImpl data(ip, ip);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "127.0.0.1");
  }

  {
    UdpMatchingDataImpl data(*pipe, ip);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(UdpMatchingData, UdpDestinationPortInput) {
  DestinationPortInput<UdpMatchingData> input;
  const Address::Ipv4Instance ip("127.0.0.1", 8080);
  const auto pipe = *Address::PipeInstance::create("/pipe/path");

  {
    UdpMatchingDataImpl data(ip, ip);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "8080");
  }

  {
    UdpMatchingDataImpl data(*pipe, ip);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(UdpMatchingData, UdpSourceIPInput) {
  SourceIPInput<UdpMatchingData> input;
  const Address::Ipv4Instance ip("127.0.0.1", 8080);
  const auto pipe = *Address::PipeInstance::create("/pipe/path");

  {
    UdpMatchingDataImpl data(ip, ip);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "127.0.0.1");
  }

  {
    UdpMatchingDataImpl data(ip, *pipe);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(UdpMatchingData, UdpSourcePortInput) {
  SourcePortInput<UdpMatchingData> input;
  const Address::Ipv4Instance ip("127.0.0.1", 8080);
  const auto pipe = *Address::PipeInstance::create("/pipe/path");

  {
    UdpMatchingDataImpl data(ip, ip);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "8080");
  }

  {
    UdpMatchingDataImpl data(ip, *pipe);
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, NetworkNamespaceInput) {
  NetworkNamespaceInput<MatchingData> input;
  MockConnectionSocket socket;
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata metadata;
  MatchingDataImpl data(socket, filter_state, metadata);

  // Test with no network namespace (default case).
  {
    socket.connection_info_provider_->setLocalAddress(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  // Test with network namespace.
  {
    socket.connection_info_provider_->setLocalAddress(
        std::make_shared<Network::Address::Ipv4Instance>(
            "127.0.0.1", 8080, nullptr, std::make_optional(std::string("/var/run/netns/ns1"))));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "/var/run/netns/ns1");
  }

  // Test with empty network namespace.
  {
    socket.connection_info_provider_->setLocalAddress(
        std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080, nullptr,
                                                         std::make_optional(std::string(""))));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }

  // Test with IPv6 address and network namespace.
  {
    socket.connection_info_provider_->setLocalAddress(
        std::make_shared<Network::Address::Ipv6Instance>(
            "::1", 8080, nullptr, true, std::make_optional(std::string("/var/run/netns/ns2"))));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "/var/run/netns/ns2");
  }

  // Test with pipe address. This should return monostate since pipes don't have network namespaces.
  {
    socket.connection_info_provider_->setLocalAddress(
        *Network::Address::PipeInstance::create("/pipe/path"));
    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

TEST(MatchingData, HttpNetworkNamespaceInput) {
  auto connection_info_provider = std::make_shared<Network::ConnectionInfoSetterImpl>(
      std::make_shared<Address::Ipv4Instance>(
          "127.0.0.1", 8080, nullptr, std::make_optional(std::string("/var/run/netns/http_ns"))),
      std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9090));

  StreamInfo::StreamInfoImpl stream_info(
      Http::Protocol::Http2, Event::GlobalTimeSystem().timeSystem(), connection_info_provider,
      StreamInfo::FilterState::LifeSpan::FilterChain);
  Http::Matching::HttpMatchingDataImpl data(stream_info);

  NetworkNamespaceInput<Http::HttpMatchingData> input;
  const auto result = input.get(data);
  EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
  EXPECT_EQ(result.stringData().value(), "/var/run/netns/http_ns");
}

TEST(UdpMatchingData, UdpNetworkNamespaceInput) {
  NetworkNamespaceInput<UdpMatchingData> input;

  // Test with network namespace.
  {
    const Address::Ipv4Instance local_ip("127.0.0.1", 8080, nullptr,
                                         std::make_optional(std::string("/var/run/netns/udp_ns")));
    const Address::Ipv4Instance remote_ip("10.0.0.1", 9090);
    UdpMatchingDataImpl data(local_ip, remote_ip);

    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData().value(), "/var/run/netns/udp_ns");
  }

  // Test without network namespace.
  {
    const Address::Ipv4Instance local_ip("127.0.0.1", 8080);
    const Address::Ipv4Instance remote_ip("10.0.0.1", 9090);
    UdpMatchingDataImpl data(local_ip, remote_ip);

    const auto result = input.get(data);
    EXPECT_EQ(result.availability(), Matcher::DataAvailability::AllDataAvailable);
    EXPECT_EQ(result.stringData(), std::nullopt);
  }
}

// Inputs that read connection data declare the Connection stage; filter state declares none.
TEST(MatchingData, AvailableAt) {
  EXPECT_EQ(DestinationIPInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(DestinationPortInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(SourceIPInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(SourcePortInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(DirectSourceIPInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(SourceTypeInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(ServerNameInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(NetworkNamespaceInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(DestinationIPInputBaseFactory<UdpMatchingData>().availableAt(),
            Matcher::DataInputStage::Connection);
  EXPECT_EQ(TransportProtocolInputFactory().availableAt(), Matcher::DataInputStage::Connection);
  EXPECT_EQ(ApplicationProtocolInputFactory().availableAt(), Matcher::DataInputStage::Connection);
  EXPECT_EQ(FilterStateInputBaseFactory<Http::HttpMatchingData>().availableAt(),
            Matcher::DataInputStage::Unknown);
}

} // namespace Matching
} // namespace Network
} // namespace Envoy
