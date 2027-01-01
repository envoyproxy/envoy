#include "envoy/common/hashable.h"

#include "source/common/http/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/application_protocol.h"
#include "source/common/network/downstream_network_namespace.h"
#include "source/common/network/filter_state_proxy_info.h"
#include "source/common/network/proxy_protocol_filter_state.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/upstream_server_name.h"
#include "source/common/network/upstream_subject_alt_names.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Network {
namespace {

class TransportSocketOptionsImplTest : public testing::Test {
public:
  TransportSocketOptionsImplTest()
      : filter_state_(StreamInfo::FilterState::LifeSpan::FilterChain) {}
  void setFilterStateObject(const std::string& key, const std::string& value) {
    auto* factory =
        Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(key);
    ASSERT_NE(nullptr, factory);
    EXPECT_EQ(key, factory->name());
    auto object = factory->createFromBytes(value);
    ASSERT_NE(nullptr, object);
    filter_state_.setData(key, std::move(object), StreamInfo::FilterState::LifeSpan::FilterChain);
  }

protected:
  StreamInfo::FilterStateImpl filter_state_;
};

TEST_F(TransportSocketOptionsImplTest, Nullptr) {
  EXPECT_EQ(nullptr, TransportSocketOptionsUtility::fromFilterState(filter_state_));
  filter_state_.setData("random_key_has_no_effect",
                        std::make_unique<UpstreamServerName>("www.example.com"),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(nullptr, TransportSocketOptionsUtility::fromFilterState(filter_state_));
}

TEST_F(TransportSocketOptionsImplTest, SharedFilterState) {
  filter_state_.setData("random_key_has_effect",
                        std::make_unique<UpstreamServerName>("www.example.com"),
                        StreamInfo::FilterState::LifeSpan::FilterChain,
                        StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  auto objects = transport_socket_options->downstreamSharedFilterStateObjects();
  EXPECT_EQ(1, objects.size());
  EXPECT_EQ("random_key_has_effect", objects.at(0).name_);
}

TEST_F(TransportSocketOptionsImplTest, UpstreamServer) {
  filter_state_.setData(UpstreamServerName::key(),
                        std::make_unique<UpstreamServerName>("www.example.com"),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  filter_state_.setData(ProxyProtocolFilterState::key(),
                        std::make_unique<ProxyProtocolFilterState>(Network::ProxyProtocolData{
                            Network::Address::InstanceConstSharedPtr(
                                new Network::Address::Ipv4Instance("202.168.0.13", 52000)),
                            Network::Address::InstanceConstSharedPtr(
                                new Network::Address::Ipv4Instance("174.2.2.222", 80))}),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  EXPECT_EQ(std::make_optional<std::string>("www.example.com"),
            transport_socket_options->serverNameOverride());
  EXPECT_EQ("202.168.0.13:52000",
            transport_socket_options->proxyProtocolOptions()->src_addr_->asStringView());
  EXPECT_TRUE(transport_socket_options->applicationProtocolListOverride().empty());
}

TEST_F(TransportSocketOptionsImplTest, ApplicationProtocols) {
  std::vector<std::string> http_alpns{Http::Utility::AlpnNames::get().Http2,
                                      Http::Utility::AlpnNames::get().Http11};
  filter_state_.setData(ApplicationProtocols::key(),
                        std::make_unique<ApplicationProtocols>(http_alpns),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  EXPECT_EQ(std::nullopt, transport_socket_options->serverNameOverride());
  EXPECT_EQ(http_alpns, transport_socket_options->applicationProtocolListOverride());
}

TEST_F(TransportSocketOptionsImplTest, Both) {
  std::vector<std::string> http_alpns{Http::Utility::AlpnNames::get().Http2,
                                      Http::Utility::AlpnNames::get().Http11};
  filter_state_.setData(UpstreamServerName::key(),
                        std::make_unique<UpstreamServerName>("www.example.com"),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  filter_state_.setData(ApplicationProtocols::key(),
                        std::make_unique<ApplicationProtocols>(http_alpns),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  EXPECT_EQ(std::make_optional<std::string>("www.example.com"),
            transport_socket_options->serverNameOverride());
  EXPECT_EQ(http_alpns, transport_socket_options->applicationProtocolListOverride());
}

class TestTransportSocketFactory : public CommonUpstreamTransportSocketFactory {
public:
  TransportSocketPtr
  createTransportSocket(TransportSocketOptionsConstSharedPtr,
                        std::shared_ptr<const Upstream::HostDescription>) const override {
    return nullptr;
  }
  absl::string_view defaultServerNameIndication() const override { return ""; }
  bool implementsSecureTransport() const override { return false; }
};

class NonHashableObj : public StreamInfo::FilterState::Object {};
class HashableObj : public StreamInfo::FilterState::Object, public Hashable {
  std::optional<uint64_t> hash() const override { return 12345; };
};

TEST_F(TransportSocketOptionsImplTest, FilterStateHashable) {
  filter_state_.setData("hashable", std::make_shared<HashableObj>(),
                        StreamInfo::FilterState::LifeSpan::FilterChain,
                        StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  TestTransportSocketFactory factory;
  std::vector<uint8_t> keys;
  factory.hashKey(keys, transport_socket_options);
  // The default Hashable::hashKey() appends the 64-bit hash in host byte order.
  const uint64_t expected_hash = 12345;
  const auto* expected_bytes = reinterpret_cast<const uint8_t*>(&expected_hash);
  EXPECT_EQ(std::vector<uint8_t>(expected_bytes, expected_bytes + sizeof(expected_hash)), keys);
}

class WideHashableObj : public StreamInfo::FilterState::Object, public Hashable {
  std::optional<uint64_t> hash() const override { return 12345; };
  void hashKey(std::vector<uint8_t>& key) const override {
    for (uint8_t i = 0; i < 16; i++) {
      key.push_back(i);
    }
  }
};

TEST_F(TransportSocketOptionsImplTest, FilterStateWideHashable) {
  filter_state_.setData("hashable", std::make_shared<WideHashableObj>(),
                        StreamInfo::FilterState::LifeSpan::FilterChain,
                        StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  TestTransportSocketFactory factory;
  std::vector<uint8_t> keys;
  factory.hashKey(keys, transport_socket_options);
  const std::vector<uint8_t> expected{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  EXPECT_EQ(expected, keys);
}

TEST_F(TransportSocketOptionsImplTest, FilterStateNonHashable) {
  filter_state_.setData("non-hashable", std::make_shared<NonHashableObj>(),
                        StreamInfo::FilterState::LifeSpan::FilterChain,
                        StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  TestTransportSocketFactory factory;
  std::vector<uint8_t> keys;
  factory.hashKey(keys, transport_socket_options);
  EXPECT_EQ(keys.size(), 0);
}

TEST_F(TransportSocketOptionsImplTest, DynamicObjects) {
  setFilterStateObject(UpstreamServerName::key(), "www.example.com");
  setFilterStateObject(ApplicationProtocols::key(), "h2,http/1.1");
  setFilterStateObject(UpstreamSubjectAltNames::key(), "www.example.com,example.com");
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  EXPECT_EQ(std::make_optional<std::string>("www.example.com"),
            transport_socket_options->serverNameOverride());
  std::vector<std::string> http_alpns{"h2", "http/1.1"};
  EXPECT_EQ(http_alpns, transport_socket_options->applicationProtocolListOverride());
  std::vector<std::string> sans{"www.example.com", "example.com"};
  EXPECT_EQ(sans, transport_socket_options->verifySubjectAltNameListOverride());
}

TEST_F(TransportSocketOptionsImplTest, MismatchedIndexedFilterStateTypesIgnored) {
  // Storing non-canonical FilterState::Object subtypes under indexed keys via string setData must
  // be safely ignored by TransportSocketOptionsUtility::fromFilterState without type confusion.
  filter_state_.setData(UpstreamServerName::key(), std::make_shared<NonHashableObj>(),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  filter_state_.setData(UpstreamSubjectAltNames::key(), std::make_shared<NonHashableObj>(),
                        StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(nullptr, TransportSocketOptionsUtility::fromFilterState(filter_state_));

  setFilterStateObject(ApplicationProtocols::key(), "h2");
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  ASSERT_NE(nullptr, transport_socket_options);
  EXPECT_EQ(std::nullopt, transport_socket_options->serverNameOverride());
  EXPECT_TRUE(transport_socket_options->verifySubjectAltNameListOverride().empty());
}

TEST_F(TransportSocketOptionsImplTest, DownstreamNetworkNamespace) {
  const std::string network_namespace_filepath = "/var/run/netns/production";

  // Create the object directly.
  auto network_namespace_obj =
      std::make_unique<DownstreamNetworkNamespace>(network_namespace_filepath);
  EXPECT_EQ(network_namespace_filepath, network_namespace_obj->value());
  EXPECT_EQ(std::make_optional<std::string>(network_namespace_filepath),
            network_namespace_obj->serializeAsString());

  // Test key.
  EXPECT_EQ("envoy.network.network_namespace", DownstreamNetworkNamespace::key());
}

TEST_F(TransportSocketOptionsImplTest, NetworkNamespaceSharedWithUpstream) {
  const std::string network_namespace_filepath = "/var/run/netns/staging";

  // Set network namespace as shared with upstream connection via indexed API.
  filter_state_.setIndexedData(
      StreamInfo::FilterStateIndex::NetworkNamespace,
      std::make_unique<DownstreamNetworkNamespace>(network_namespace_filepath),
      StreamInfo::FilterState::LifeSpan::Connection,
      StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);

  EXPECT_TRUE(filter_state_.hasIndexedData(StreamInfo::FilterStateIndex::NetworkNamespace));
  EXPECT_TRUE(filter_state_.hasDataWithName(DownstreamNetworkNamespace::key()));

  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  ASSERT_NE(nullptr, transport_socket_options);

  auto objects = transport_socket_options->downstreamSharedFilterStateObjects();
  EXPECT_EQ(1, objects.size());
  EXPECT_EQ(DownstreamNetworkNamespace::key(), objects.at(0).name_);

  // Verify we can retrieve the network namespace from the filter state object.
  const auto* network_namespace_state =
      dynamic_cast<const DownstreamNetworkNamespace*>(objects.at(0).data_.get());
  ASSERT_NE(nullptr, network_namespace_state);
  EXPECT_EQ(network_namespace_filepath, network_namespace_state->value());
}

TEST_F(TransportSocketOptionsImplTest, NetworkNamespaceTypedIndexedSharedWithUpstream) {
  const std::string network_namespace_filepath = "/var/run/netns/staging";

  // Set network namespace as shared with upstream connection via typed indexed API.
  filter_state_.setIndexedData<StreamInfo::FilterStateIndex::NetworkNamespace>(
      std::make_unique<DownstreamNetworkNamespace>(network_namespace_filepath),
      StreamInfo::FilterState::LifeSpan::Connection,
      StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);

  EXPECT_TRUE(filter_state_.hasIndexedData(StreamInfo::FilterStateIndex::NetworkNamespace));
  EXPECT_TRUE(filter_state_.hasDataWithName(DownstreamNetworkNamespace::key()));
  const auto* typed_ns =
      filter_state_.getIndexedDataReadOnly<StreamInfo::FilterStateIndex::NetworkNamespace>();
  ASSERT_NE(nullptr, typed_ns);
  EXPECT_EQ(network_namespace_filepath, typed_ns->value());

  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  ASSERT_NE(nullptr, transport_socket_options);

  auto objects = transport_socket_options->downstreamSharedFilterStateObjects();
  EXPECT_EQ(1, objects.size());
  EXPECT_EQ(DownstreamNetworkNamespace::key(), objects.at(0).name_);
}

TEST_F(TransportSocketOptionsImplTest, NetworkNamespaceDynamicObject) {
  setFilterStateObject(DownstreamNetworkNamespace::key(), "/var/run/netns/development");

  // When network namespace is set alone without shared flag, it won't create transport socket
  // options.
  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  EXPECT_EQ(nullptr, transport_socket_options);
}

TEST_F(TransportSocketOptionsImplTest, Http11ProxyInfoFromWellKnownKey) {
  setFilterStateObject(Http11ProxyInfoFilterState::key(), "www.example.com:443,127.0.0.1:15002");

  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  ASSERT_NE(nullptr, transport_socket_options);
  ASSERT_TRUE(transport_socket_options->http11ProxyInfo().has_value());
  EXPECT_EQ("www.example.com:443", transport_socket_options->http11ProxyInfo()->hostname);
  EXPECT_EQ("127.0.0.1:15002",
            transport_socket_options->http11ProxyInfo()->proxy_address->asStringView());
}

TEST_F(TransportSocketOptionsImplTest, Http11ProxyInfoIpv6ProxyAddressBracketed) {
  setFilterStateObject(Http11ProxyInfoFilterState::key(), "www.example.com:443,[::1]:15002");

  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  ASSERT_NE(nullptr, transport_socket_options);
  ASSERT_TRUE(transport_socket_options->http11ProxyInfo().has_value());
  EXPECT_EQ("www.example.com:443", transport_socket_options->http11ProxyInfo()->hostname);
  EXPECT_EQ(Address::IpVersion::v6,
            transport_socket_options->http11ProxyInfo()->proxy_address->ip()->version());
  EXPECT_EQ("::1",
            transport_socket_options->http11ProxyInfo()->proxy_address->ip()->addressAsString());
  EXPECT_EQ(15002, transport_socket_options->http11ProxyInfo()->proxy_address->ip()->port());
}

TEST_F(TransportSocketOptionsImplTest, Http11ProxyInfoInvalidEncodingsAreRejected) {
  // Add another valid option so that TransportSocketOptions are still created even if proxy-info is
  // rejected.
  setFilterStateObject(UpstreamServerName::key(), "www.example.com");

  auto* factory = Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
      Http11ProxyInfoFilterState::key());
  ASSERT_NE(nullptr, factory);

  auto expectRejected = [&](absl::string_view bytes) {
    SCOPED_TRACE(std::string(bytes));
    EXPECT_EQ(nullptr, factory->createFromBytes(bytes));
  };

  // - Invalid format (no comma, empty parts)
  expectRejected("example.com:443");
  expectRejected(",127.0.0.1:15002");
  expectRejected("example.com:443,");

  // - Invalid proxy address
  expectRejected("example.com:443,not-an-ip");

  // - IPv6 proxy address format: requires bracket notation
  expectRejected("example.com:443,::1:15002");

  auto transport_socket_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  ASSERT_NE(nullptr, transport_socket_options);
  EXPECT_FALSE(transport_socket_options->http11ProxyInfo().has_value());
}

TEST_F(TransportSocketOptionsImplTest, ServerNameDecoratingAllFieldsDelegation) {
  // Populate full inner options: SANs, ProxyProtocol, FilterState, ALPN, Http11Proxy
  setFilterStateObject(UpstreamServerName::key(), "inner.example.com");
  setFilterStateObject(ApplicationProtocols::key(), "h2,http/1.1");
  setFilterStateObject(UpstreamSubjectAltNames::key(), "inner.example.com,inner-alt.example.com");
  setFilterStateObject(Http11ProxyInfoFilterState::key(), "inner.example.com:443,127.0.0.1:15002");
  filter_state_.setData("shared_key", std::make_unique<UpstreamServerName>("inner.example.com"),
                        StreamInfo::FilterState::LifeSpan::FilterChain,
                        StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  auto inner_options = TransportSocketOptionsUtility::fromFilterState(filter_state_);
  ASSERT_NE(nullptr, inner_options);
  auto decorated_options = std::make_shared<ServerNameDecoratingTransportSocketOptions>(
      "override.example.com", inner_options);
  EXPECT_EQ(std::make_optional<std::string>("override.example.com"),
            decorated_options->serverNameOverride());
  std::vector<std::string> expected_alpns{"h2", "http/1.1"};
  EXPECT_EQ(expected_alpns, decorated_options->applicationProtocolListOverride());
  std::vector<std::string> expected_sans{"inner.example.com", "inner-alt.example.com"};
  EXPECT_EQ(expected_sans, decorated_options->verifySubjectAltNameListOverride());
  ASSERT_TRUE(decorated_options->http11ProxyInfo().has_value());
  EXPECT_EQ("inner.example.com:443", decorated_options->http11ProxyInfo()->hostname);
  EXPECT_EQ(1, decorated_options->downstreamSharedFilterStateObjects().size());
}

TEST_F(TransportSocketOptionsImplTest, ServerNameAndAlpnDecoratingChaining) {
  // Test chaining: ServerNameDecorator wrapping AlpnDecorator
  auto base_options = std::make_shared<TransportSocketOptionsImpl>("base.example.com");
  std::vector<std::string> custom_alpns{"custom-alpn"};
  auto alpn_decorated = std::make_shared<AlpnDecoratingTransportSocketOptions>(
      std::vector<std::string>(custom_alpns), base_options);
  auto full_decorated = std::make_shared<ServerNameDecoratingTransportSocketOptions>(
      "overridden.example.com", alpn_decorated);
  EXPECT_EQ(std::make_optional<std::string>("overridden.example.com"),
            full_decorated->serverNameOverride());
  EXPECT_EQ(custom_alpns, full_decorated->applicationProtocolFallback());
}

TEST_F(TransportSocketOptionsImplTest, ServerNameDecoratingNullInnerOptions) {
  auto null_decorated = std::make_shared<ServerNameDecoratingTransportSocketOptions>(
      "standalone.example.com", nullptr);
  EXPECT_EQ(std::make_optional<std::string>("standalone.example.com"),
            null_decorated->serverNameOverride());
  EXPECT_TRUE(null_decorated->verifySubjectAltNameListOverride().empty());
  EXPECT_TRUE(null_decorated->applicationProtocolListOverride().empty());
  EXPECT_TRUE(null_decorated->applicationProtocolFallback().empty());
  EXPECT_FALSE(null_decorated->proxyProtocolOptions().has_value());
  EXPECT_FALSE(null_decorated->http11ProxyInfo().has_value());
  EXPECT_TRUE(null_decorated->downstreamSharedFilterStateObjects().empty());
}

TEST_F(TransportSocketOptionsImplTest,
       ServerNameDecoratingTransportSocketOptionsOverrideAndPassThrough) {
  std::vector<std::string> http_alpns{"h2", "http/1.1"};
  auto inner_options = std::make_shared<TransportSocketOptionsImpl>(
      "original.server.com", std::vector<std::string>{"san1.com"},
      std::vector<std::string>(http_alpns));
  ServerNameDecoratingTransportSocketOptions decorated("override.service.target", inner_options);
  EXPECT_EQ(std::make_optional<std::string>("override.service.target"),
            decorated.serverNameOverride());
  EXPECT_EQ(std::vector<std::string>{"san1.com"}, decorated.verifySubjectAltNameListOverride());
  EXPECT_EQ(http_alpns, decorated.applicationProtocolListOverride());
}
TEST_F(TransportSocketOptionsImplTest,
       ServerNameDecoratingTransportSocketOptionsEmptyStringIsNullopt) {
  auto inner_options = std::make_shared<TransportSocketOptionsImpl>("original.server.com");
  ServerNameDecoratingTransportSocketOptions decorated("", inner_options);
  EXPECT_EQ(std::nullopt, decorated.serverNameOverride());
}
TEST_F(TransportSocketOptionsImplTest, ServerNameDecoratingTransportSocketOptionsNullInnerOptions) {
  ServerNameDecoratingTransportSocketOptions decorated("override.service.target", nullptr);
  EXPECT_EQ(std::make_optional<std::string>("override.service.target"),
            decorated.serverNameOverride());
  EXPECT_TRUE(decorated.verifySubjectAltNameListOverride().empty());
  EXPECT_TRUE(decorated.applicationProtocolListOverride().empty());
  EXPECT_TRUE(decorated.applicationProtocolFallback().empty());
  EXPECT_EQ(std::nullopt, decorated.proxyProtocolOptions());
  EXPECT_FALSE(decorated.http11ProxyInfo().has_value());
  EXPECT_TRUE(decorated.downstreamSharedFilterStateObjects().empty());
}

TEST(PeerAddressDecoratingTransportSocketOptionsTest, OverridesPeerAddressAndForwardsTheRest) {
  const auto peer = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9001);
  const auto proxy = std::make_shared<Address::Ipv4Instance>("10.0.0.9", 3128);
  auto inner = std::make_shared<TransportSocketOptionsImpl>(
      "www.example.com", std::vector<std::string>{"san"}, std::vector<std::string>{"h2"},
      std::vector<std::string>{"http/1.1"}, std::nullopt,
      std::make_unique<StreamInfo::FilterState::Objects>(),
      std::make_unique<TransportSocketOptions::Http11ProxyInfo>("target:443", proxy));

  const PeerAddressDecoratingTransportSocketOptions decorated(peer, inner);
  EXPECT_EQ(peer, decorated.peerAddressOverride());
  EXPECT_EQ(inner->serverNameOverride(), decorated.serverNameOverride());
  EXPECT_EQ(inner->verifySubjectAltNameListOverride(),
            decorated.verifySubjectAltNameListOverride());
  EXPECT_EQ(inner->applicationProtocolListOverride(), decorated.applicationProtocolListOverride());
  EXPECT_EQ(inner->applicationProtocolFallback(), decorated.applicationProtocolFallback());
  EXPECT_EQ(std::nullopt, decorated.proxyProtocolOptions());
  ASSERT_TRUE(decorated.http11ProxyInfo().has_value());
  EXPECT_EQ("target:443", decorated.http11ProxyInfo()->hostname);
  EXPECT_EQ(proxy, decorated.http11ProxyInfo()->proxy_address);
  EXPECT_EQ(&inner->downstreamSharedFilterStateObjects(),
            &decorated.downstreamSharedFilterStateObjects());
}

TEST(PeerAddressDecoratingTransportSocketOptionsTest, NullInnerOptionsUseDefaults) {
  const auto peer = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9001);
  const PeerAddressDecoratingTransportSocketOptions decorated(peer, nullptr);
  EXPECT_EQ(peer, decorated.peerAddressOverride());
  EXPECT_EQ(std::nullopt, decorated.serverNameOverride());
  EXPECT_TRUE(decorated.verifySubjectAltNameListOverride().empty());
  EXPECT_TRUE(decorated.applicationProtocolListOverride().empty());
  EXPECT_TRUE(decorated.applicationProtocolFallback().empty());
  EXPECT_EQ(std::nullopt, decorated.proxyProtocolOptions());
  EXPECT_FALSE(decorated.http11ProxyInfo().has_value());
  EXPECT_TRUE(decorated.downstreamSharedFilterStateObjects().empty());
}

TEST(PeerAddressDecoratingTransportSocketOptionsTest, OtherDecoratorsForwardPeerAddress) {
  const auto peer = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9001);
  const auto inner = std::make_shared<PeerAddressDecoratingTransportSocketOptions>(peer, nullptr);
  EXPECT_EQ(
      peer,
      ServerNameDecoratingTransportSocketOptions("www.example.com", inner).peerAddressOverride());
  EXPECT_EQ(peer, AlpnDecoratingTransportSocketOptions({"h2"}, inner).peerAddressOverride());
  EXPECT_EQ(peer, Http11ProxyDecoratingTransportSocketOptions(
                      TransportSocketOptions::Http11ProxyInfo(
                          "www.example.com:443",
                          std::make_shared<Address::Ipv4Instance>("10.0.0.9", 3128)),
                      inner)
                      .peerAddressOverride());
  EXPECT_EQ(nullptr, TransportSocketOptionsImpl().peerAddressOverride());
}

TEST(TransportSocketOptionsUtilityTest, WithPeerAddressKeepsOptionsForTheHostAddress) {
  const auto host_address = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9000);
  // A different instance with the same value is the host's address too.
  const auto peer = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9000);
  const auto options = std::make_shared<TransportSocketOptionsImpl>("www.example.com");

  EXPECT_EQ(options, TransportSocketOptionsUtility::withPeerAddress(options, peer, host_address));
  EXPECT_EQ(nullptr, TransportSocketOptionsUtility::withPeerAddress(nullptr, peer, host_address));
}

TEST(TransportSocketOptionsUtilityTest, WithPeerAddressOverridesAnotherAddress) {
  const auto host_address = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9000);
  const auto options = std::make_shared<TransportSocketOptionsImpl>("www.example.com");

  for (const auto& peer : std::vector<Address::InstanceConstSharedPtr>{
           std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9001),
           std::make_shared<Address::Ipv4Instance>("10.0.0.2", 9000)}) {
    const auto decorated =
        TransportSocketOptionsUtility::withPeerAddress(options, peer, host_address);
    ASSERT_NE(nullptr, decorated);
    EXPECT_EQ(peer, decorated->peerAddressOverride()) << peer->asString();
    EXPECT_EQ(options->serverNameOverride(), decorated->serverNameOverride());
  }
}

TEST(TransportSocketOptionsUtilityTest, WithPeerAddressOverridesWhenTheHostAddressIsUnknown) {
  const auto peer = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9000);
  const auto decorated = TransportSocketOptionsUtility::withPeerAddress(nullptr, peer, nullptr);
  ASSERT_NE(nullptr, decorated);
  EXPECT_EQ(peer, decorated->peerAddressOverride());
}

TEST(TransportSocketOptionsUtilityTest, WithPeerAddressReplacesAnEarlierOverride) {
  const auto host_address = std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9000);
  const auto earlier = std::make_shared<PeerAddressDecoratingTransportSocketOptions>(
      std::make_shared<Address::Ipv4Instance>("10.0.0.1", 9001), nullptr);

  // Dialing the host's own address must not keep the override of an earlier dial.
  const auto decorated =
      TransportSocketOptionsUtility::withPeerAddress(earlier, host_address, host_address);
  ASSERT_NE(nullptr, decorated);
  EXPECT_EQ(host_address, decorated->peerAddressOverride());
}

} // namespace
} // namespace Network
} // namespace Envoy
