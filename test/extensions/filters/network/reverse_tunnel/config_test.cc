#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/base.pb.validate.h"
#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/config/core/v3/protocol.pb.validate.h"
#include "envoy/extensions/clusters/reverse_connection/v3/reverse_connection.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/common/assert.h"
#include "source/common/common/cleanup.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/bootstrap/reverse_tunnel/http1/http1_handshake_responder.h"
#include "source/extensions/filters/network/reverse_tunnel/config.h"
#include "source/extensions/filters/network/reverse_tunnel/reverse_tunnel_filter.h"

#include "test/mocks/init/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ReverseTunnel {
namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;

Cleanup setExtension(const envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::
                         v3::UpstreamReverseConnectionSocketInterface& config,
                     Server::Configuration::ServerFactoryContext& context) {
  auto* acceptor =
      const_cast<Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptor*>(getAcceptor());
  RELEASE_ASSERT(acceptor != nullptr, "upstream reverse_tunnel socket interface must be linked");
  auto* prev = acceptor->extension_;
  auto* extension = new Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension(
      *acceptor, context, config);
  acceptor->extension_ = extension;

  return Cleanup([acceptor, prev, extension] {
    acceptor->extension_ = prev;
    delete extension;
  });
}

// Fixture that installs a valid upstream reverse tunnel acceptor extension, which the filter
// factory requires, so each test exercises the filter proto rather than the extension wiring.
class ReverseTunnelFilterConfigFactoryTest : public testing::Test {
protected:
  void SetUp() override {
    acceptor_ =
        const_cast<Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptor*>(getAcceptor());
    RELEASE_ASSERT(acceptor_ != nullptr, "upstream reverse_tunnel socket interface must be linked");
    envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
        UpstreamReverseConnectionSocketInterface extension_config;
    extension_config.set_max_connections_per_node(100);
    prev_extension_ = acceptor_->extension_;
    extension_ =
        std::make_unique<Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension>(
            *acceptor_, server_context_, extension_config);
    acceptor_->extension_ = extension_.get();
  }

  void TearDown() override { acceptor_->extension_ = prev_extension_; }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptor* acceptor_{nullptr};
  Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension* prev_extension_{
      nullptr};
  std::unique_ptr<Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptorExtension>
      extension_;
};

TEST_F(ReverseTunnelFilterConfigFactoryTest, ValidConfiguration) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
ping_interval:
  seconds: 5
request_path: "/custom/reverse"
request_method: PUT
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, DefaultConfiguration) {
  ReverseTunnelFilterConfigFactory factory;

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  // Set minimum required fields for configuration.
  proto_config.set_request_path("/reverse_connections/request");
  proto_config.set_request_method(envoy::config::core::v3::POST);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigProperties) {
  ReverseTunnelFilterConfigFactory factory;

  EXPECT_EQ("envoy.filters.network.reverse_tunnel", factory.name());

  ProtobufTypes::MessagePtr empty_config = factory.createEmptyConfigProto();
  EXPECT_TRUE(empty_config != nullptr);
  EXPECT_EQ("envoy.extensions.filters.network.reverse_tunnel.v3.ReverseTunnel",
            empty_config->GetTypeName());
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationNoValidation) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
ping_interval:
  seconds: 1
  nanos: 500000000
request_path: "/test/path"
request_method: POST
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, MinimalConfigurationYaml) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/minimal"
request_method: POST
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, FactoryType) {
  ReverseTunnelFilterConfigFactory factory;

  // Test that the factory name matches expected.
  EXPECT_EQ("envoy.filters.network.reverse_tunnel", factory.name());
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, CreateFilterFactoryFromProtoTyped) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
ping_interval:
  seconds: 3
request_path: "/factory/test"
request_method: PUT
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  // Test the factory callback creates the filter properly.
  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithValidation) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
ping_interval:
  seconds: 5
request_path: "/reverse_connections/request"
request_method: GET
validation:
  node_id_format: "expected-node-id"
  cluster_id_format: "expected-cluster-id"
  emit_dynamic_metadata: true
  dynamic_metadata_namespace: "envoy.filters.network.reverse_tunnel"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithStaticValidation) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  node_id_format: "expected-static-node"
  cluster_id_format: "expected-static-cluster"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithMetadataEmission) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  node_id_format: "test-node"
  cluster_id_format: "test-cluster"
  emit_dynamic_metadata: true
  dynamic_metadata_namespace: "custom.namespace"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithInvalidFormatter) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  node_id_format: "%INVALID_FORMATTER_COMMAND()%"
  cluster_id_format: "valid-cluster"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;

  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_THAT(result, HasStatusMessage(testing::HasSubstr("Failed to parse node_id_format")));
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithInvalidClusterIdFormatter) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  node_id_format: "valid-node"
  cluster_id_format: "%INVALID_FORMATTER_COMMAND()%"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;

  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_THAT(result, HasStatusMessage(testing::HasSubstr("Failed to parse cluster_id_format")));
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithOnlyNodeIdValidation) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  node_id_format: "expected-node"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithOnlyClusterIdValidation) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  cluster_id_format: "expected-cluster"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithOnlyTenantIdValidation) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  tenant_id_format: "expected-tenant"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();

  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationWithInvalidTenantIdFormatter) {
  ReverseTunnelFilterConfigFactory factory;

  const std::string yaml_string = R"EOF(
request_path: "/reverse_connections/request"
request_method: GET
validation:
  node_id_format: "valid-node"
  cluster_id_format: "valid-cluster"
  tenant_id_format: "%INVALID_FORMATTER_COMMAND()%"
)EOF";

  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;

  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_THAT(result, HasStatusMessage(testing::HasSubstr("Failed to parse tenant_id_format")));
}

// Tests that the ReverseTunnelFilterConfig is formed properly and the filter construction works.
TEST_F(ReverseTunnelFilterConfigFactoryTest, ConfigurationSkipRebalancingEnabled) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  proto_config.set_skip_rebalancing(true);
  proto_config.set_request_path("/request");
  proto_config.set_request_method(envoy::config::core::v3::POST);

  ReverseTunnelFilterConfigFactory factory;
  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();
  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

// Without the upstream reverse tunnel acceptor bootstrap extension the filter cannot register
// tunnels, so the factory rejects it at config load. This test deliberately omits the fixture so
// no extension is installed.
TEST(ReverseTunnelFilterConfigFactoryNoExtensionTest, FilterRejectedWithoutBootstrapExtension) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  proto_config.set_request_path("/reverse_connections/request");
  proto_config.set_request_method(envoy::config::core::v3::GET);

  ReverseTunnelFilterConfigFactory factory;
  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_THAT(result,
              HasStatusMessage(testing::HasSubstr("UpstreamReverseConnectionSocketInterface")));
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConnectionLimitRejectedWhenCapIsSetToZero) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  proto_config.set_enable_connection_limit(true);

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context;
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface extension_config;
  extension_config.set_max_connections_per_node(0);
  auto cleanup = setExtension(extension_config, server_context);

  ReverseTunnelFilterConfigFactory factory;
  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_THAT(result, HasStatusMessage(testing::HasSubstr("max_connections_per_node")));
}

TEST_F(ReverseTunnelFilterConfigFactoryTest, ConnectionLimitAcceptedWhenCapIsGreaterThanZero) {
  envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel proto_config;
  proto_config.set_enable_connection_limit(true);

  NiceMock<Server::Configuration::MockServerFactoryContext> server_context;
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface extension_config;
  extension_config.set_max_connections_per_node(1);
  auto cleanup = setExtension(extension_config, server_context);

  ReverseTunnelFilterConfigFactory factory;
  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = factory.createFilterFactoryFromProto(proto_config, context);
  ASSERT_OK(result);
  Network::FilterFactoryCb cb = result.value();
  EXPECT_TRUE(cb != nullptr);

  Network::MockFilterManager filter_manager;
  EXPECT_CALL(filter_manager, addReadFilter(_));
  cb(filter_manager);
}

namespace {

using ReverseTunnelProto = envoy::extensions::filters::network::reverse_tunnel::v3::ReverseTunnel;
using ::Envoy::Extensions::Bootstrap::ReverseConnection::ResponderHandshake;
using ::Envoy::Extensions::Bootstrap::ReverseConnection::ResponderHandshakeCallbacks;
using ::Envoy::Extensions::Bootstrap::ReverseConnection::ResponderHandshakeConfigurator;
using ::Envoy::Extensions::Bootstrap::ReverseConnection::
    ResponderHandshakeConfiguratorConstSharedPtr;
using ::Envoy::Extensions::Bootstrap::ReverseConnection::ResponderHandshakeConfiguratorFactory;
using ::Envoy::Extensions::Bootstrap::ReverseConnection::ResponderHandshakePtr;

// Minimal responder handshake used by the test factory below.
class TestResponderHandshake : public ResponderHandshake {
  Network::FilterStatus onData(Buffer::Instance&) override {
    return Network::FilterStatus::StopIteration;
  }
};

class TestResponderHandshakeConfigurator : public ResponderHandshakeConfigurator {
public:
  ResponderHandshakePtr createHandshake(ResponderHandshakeCallbacks&) const override {
    return std::make_unique<TestResponderHandshake>();
  }
};

// Test factory registered under a distinct name so custom_handshake selection can be observed.
// Its typed config type is distinct from the in-tree factories' types, which the factory registry
// requires within a category.
class TestResponderHandshakeConfiguratorFactory : public ResponderHandshakeConfiguratorFactory {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::config::core::v3::KeepaliveSettings>();
  }
  std::string name() const override { return "envoy.reverse_tunnel.responder_handshake.test"; }

  absl::StatusOr<ResponderHandshakeConfiguratorConstSharedPtr>
  createConfigurator(const Protobuf::Message& config,
                     Server::Configuration::FactoryContext&) override {
    MessageUtil::downcastAndValidate<const envoy::config::core::v3::KeepaliveSettings&>(
        config, ProtobufMessage::getStrictValidationVisitor());
    if (!status_.ok()) {
      return status_;
    }
    return configurator_;
  }

  absl::Status status_;

  std::shared_ptr<TestResponderHandshakeConfigurator> configurator_{
      std::make_shared<TestResponderHandshakeConfigurator>()};
};

} // namespace

// A config with only the top-level framing fields uses the HTTP/1 handshake with that framing.
TEST_F(ReverseTunnelFilterConfigFactoryTest, TopLevelFramingConfiguresHttp1Handshake) {
  const std::string yaml_string = R"EOF(
request_path: "/legacy"
request_method: POST
)EOF";
  ReverseTunnelProto proto_config;
  TestUtility::loadFromYaml(yaml_string, proto_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto config = ReverseTunnelFilterConfig::create(proto_config, context);
  ASSERT_OK(config);
  const auto* http1 =
      dynamic_cast<const Bootstrap::ReverseConnection::Http1HandshakeResponderConfigurator*>(
          &config.value()->handshakeConfigurator());
  ASSERT_NE(nullptr, http1);
  EXPECT_EQ("/legacy", http1->specForTest().path);
  EXPECT_EQ("POST", http1->specForTest().method);
  EXPECT_FALSE(http1->specForTest().use_http_upgrade);
}

// custom_handshake is rejected together with any of the top-level HTTP/1 framing fields.
TEST_F(ReverseTunnelFilterConfigFactoryTest, CustomHandshakeWithLegacyFramingFieldsRejected) {
  const std::vector<std::function<void(ReverseTunnelProto&)>> set_framing_field = {
      [](ReverseTunnelProto& config) { config.set_request_path("/legacy"); },
      [](ReverseTunnelProto& config) { config.set_request_method(envoy::config::core::v3::POST); },
      [](ReverseTunnelProto& config) { config.set_use_http_upgrade(true); },
  };
  for (const auto& set_field : set_framing_field) {
    ReverseTunnelProto proto_config;
    set_field(proto_config);
    proto_config.mutable_custom_handshake()->set_name(
        "envoy.reverse_tunnel.responder_handshake.test");

    NiceMock<Server::Configuration::MockFactoryContext> context;
    auto result = ReverseTunnelFilterConfig::create(proto_config, context);
    EXPECT_THAT(result, HasStatusMessage(
                            testing::HasSubstr("custom_handshake cannot be set together with")));
  }
}

// A custom_handshake extension selects its factory by type URL, not by name, and the factory's
// configurator is installed on the filter config.
TEST_F(ReverseTunnelFilterConfigFactoryTest, CustomHandshakeSelectsFactory) {
  TestResponderHandshakeConfiguratorFactory test_factory;
  Registry::InjectFactory<ResponderHandshakeConfiguratorFactory> injection(test_factory);

  ReverseTunnelProto proto_config;
  auto* custom = proto_config.mutable_custom_handshake();
  custom->set_name("unregistered_name");
  envoy::config::core::v3::KeepaliveSettings keepalive;
  keepalive.mutable_timeout()->set_seconds(1);
  std::ignore = custom->mutable_typed_config()->PackFrom(keepalive);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto config = ReverseTunnelFilterConfig::create(proto_config, context);
  ASSERT_OK(config);
  EXPECT_EQ(test_factory.configurator_.get(), &config.value()->handshakeConfigurator());
}

// A factory that returns no configurator fails the filter config.
TEST_F(ReverseTunnelFilterConfigFactoryTest, CustomHandshakeNullConfiguratorRejected) {
  TestResponderHandshakeConfiguratorFactory test_factory;
  test_factory.configurator_ = nullptr;
  Registry::InjectFactory<ResponderHandshakeConfiguratorFactory> injection(test_factory);

  ReverseTunnelProto proto_config;
  auto* custom = proto_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.responder_handshake.test");
  envoy::config::core::v3::KeepaliveSettings keepalive;
  keepalive.mutable_timeout()->set_seconds(1);
  std::ignore = custom->mutable_typed_config()->PackFrom(keepalive);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = ReverseTunnelFilterConfig::create(proto_config, context);
  EXPECT_THAT(result, HasStatusMessage(testing::HasSubstr("returned no configurator")));
}

// An error from the factory's createConfigurator() fails the filter config.
TEST_F(ReverseTunnelFilterConfigFactoryTest, CustomHandshakeConfiguratorErrorRejected) {
  TestResponderHandshakeConfiguratorFactory test_factory;
  test_factory.status_ = absl::InvalidArgumentError("test handshake rejected its config");
  Registry::InjectFactory<ResponderHandshakeConfiguratorFactory> injection(test_factory);

  ReverseTunnelProto proto_config;
  auto* custom = proto_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.responder_handshake.test");
  envoy::config::core::v3::KeepaliveSettings keepalive;
  keepalive.mutable_timeout()->set_seconds(1);
  std::ignore = custom->mutable_typed_config()->PackFrom(keepalive);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  EXPECT_THAT(ReverseTunnelFilterConfig::create(proto_config, context),
              HasStatusMessage("test handshake rejected its config"));
}

// The built-in HTTP/1 handshake selected through custom_handshake takes its framing from its
// typed config.
TEST_F(ReverseTunnelFilterConfigFactoryTest, CustomHandshakeHttp1TypedConfigFraming) {
  ReverseTunnelProto proto_config;
  auto* custom = proto_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.responder_handshake.http1");
  envoy::extensions::filters::network::reverse_tunnel::v3::HttpHandshakeConfig http1_config;
  http1_config.set_request_path("/explicit");
  http1_config.set_request_method(envoy::config::core::v3::POST);
  http1_config.set_use_http_upgrade(true);
  std::ignore = custom->mutable_typed_config()->PackFrom(http1_config);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  auto result = ReverseTunnelFilterConfig::create(proto_config, context);
  ASSERT_OK(result);
  const auto* http1 = dynamic_cast<const ::Envoy::Extensions::Bootstrap::ReverseConnection::
                                       Http1HandshakeResponderConfigurator*>(
      &result.value()->handshakeConfigurator());
  ASSERT_NE(http1, nullptr);
  EXPECT_EQ(http1->specForTest().path, "/explicit");
  EXPECT_EQ(http1->specForTest().method, "POST");
  EXPECT_TRUE(http1->specForTest().use_http_upgrade);
}

// A typed_config type that no responder handshake factory registers is rejected.
TEST_F(ReverseTunnelFilterConfigFactoryTest, CustomHandshakeUnknownFactoryTypeRejected) {
  ReverseTunnelProto proto_config;
  auto* custom = proto_config.mutable_custom_handshake();
  custom->set_name("envoy.reverse_tunnel.responder_handshake.unknown");
  std::ignore =
      custom->mutable_typed_config()->PackFrom(envoy::config::core::v3::KeepaliveSettings());

  NiceMock<Server::Configuration::MockFactoryContext> context;
  EXPECT_THAT(ReverseTunnelFilterConfig::create(proto_config, context),
              HasStatusMessage("reverse_tunnel: no responder handshake is registered for the type "
                               "'type.googleapis.com/envoy.config.core.v3.KeepaliveSettings'"));
}

// --- Onboarding ---

class ReverseTunnelOnboardingConfigTest : public testing::Test {
protected:
  ReverseTunnelOnboardingConfigTest() : responder_info_(addResponder(context_)) {
    nameListener(context_, "listener.127.0.0.1_10000.");
  }

  // Gives the context the stats prefix a listener's own filter chain has.
  void nameListener(NiceMock<Server::Configuration::MockFactoryContext>& context,
                    const std::string& prefix) {
    scopes_.push_back(scope_store_.createScope(prefix));
    ON_CALL(context, prefixedScope()).WillByDefault(testing::ReturnRef(*scopes_.back()));
  }

  // Adds a static reverse connection cluster named responder that opted in to onboarding, with a
  // 4 s HTTP/2 keepalive interval, 10 percent jitter and a 12 s timeout.
  static std::shared_ptr<Upstream::MockClusterInfo>
  addResponder(NiceMock<Server::Configuration::MockFactoryContext>& context) {
    auto& cluster_manager = context.server_factory_context_.cluster_manager_;
    cluster_manager.initializeClusters({"responder"}, {});
    auto info = cluster_manager.active_clusters_["responder"]->info_;
    envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig
        cluster_config;
    cluster_config.set_onboarding(true);
    setClusterType(*info, cluster_config);
    auto* keepalive = info->http2_options_.mutable_connection_keepalive();
    keepalive->mutable_interval()->set_seconds(4);
    keepalive->mutable_interval_jitter()->set_value(10);
    keepalive->mutable_timeout()->set_seconds(12);
    return info;
  }

  static void setClusterType(Upstream::MockClusterInfo& info,
                             const Protobuf::Message& typed_config) {
    auto cluster_type = std::make_unique<envoy::config::cluster::v3::Cluster::CustomClusterType>();
    cluster_type->set_name("envoy.clusters.reverse_connection");
    std::ignore = cluster_type->mutable_typed_config()->PackFrom(typed_config);
    info.cluster_type_ = std::move(cluster_type);
  }

  // Installs the bootstrap extension the filter reads tenant isolation and the per-node limit from.
  Cleanup installExtension(bool tenant_isolation = false, uint32_t max_connections_per_node = 0) {
    envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
        UpstreamReverseConnectionSocketInterface config;
    config.mutable_enable_tenant_isolation()->set_value(tenant_isolation);
    config.set_max_connections_per_node(max_connections_per_node);
    return setExtension(config, server_context_);
  }

  static ReverseTunnelProto onboardingProto(const std::string& node_id_format,
                                            const std::string& tenant_id_format = "") {
    ReverseTunnelProto proto_config;
    proto_config.mutable_ping_interval()->set_seconds(1);
    proto_config.mutable_onboarding()->set_responder_cluster("responder");
    proto_config.mutable_onboarding()->mutable_enabled()->mutable_default_value()->set_value(true);
    proto_config.mutable_onboarding()->mutable_enabled()->set_runtime_key(
        "reverse_tunnel.onboarding.enabled");
    if (!node_id_format.empty() || !tenant_id_format.empty()) {
      proto_config.mutable_validation()->set_node_id_format(node_id_format);
      proto_config.mutable_validation()->set_tenant_id_format(tenant_id_format);
    }
    return proto_config;
  }

  absl::StatusOr<std::shared_ptr<ReverseTunnelFilterConfig>>
  create(const ReverseTunnelProto& proto) {
    return ReverseTunnelFilterConfig::create(proto, context_);
  }

  Stats::IsolatedStoreImpl scope_store_;
  std::vector<Stats::ScopeSharedPtr> scopes_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
  const std::shared_ptr<Upstream::MockClusterInfo> responder_info_;
};

TEST_F(ReverseTunnelOnboardingConfigTest, BuildsTheSnapshotFromTheListenerAndCluster) {
  const Cleanup extension = installExtension();
  // The init target ends the window in which a second chain of this build is refused.
  EXPECT_CALL(context_.init_manager_, add(_));
  auto config = create(onboardingProto("%FILTER_STATE(node_id)%"));
  ASSERT_OK(config);
  const auto& onboarding = (*config)->onboarding();
  ASSERT_NE(onboarding, nullptr);
  EXPECT_EQ(onboarding->responderCluster(), "responder");
  EXPECT_EQ(onboarding->minIdlePerWorker(), 1);
  EXPECT_EQ(onboarding->pingInterval(), std::chrono::milliseconds(1000));
  // The cluster keepalive's 4 s interval, its 10 percent jitter, its 12 s timeout and a second.
  EXPECT_EQ(onboarding->failureWindow(), std::chrono::milliseconds(4000 + 400 + 12000 + 1000));
  EXPECT_FALSE(onboarding->backoffByTenant());
  EXPECT_TRUE(onboarding->valid());
  EXPECT_TRUE(onboarding->enabledByRuntime());
  EXPECT_FALSE((*config)->requireValidatedPeer());

  // A listener without onboarding builds none.
  auto plain = create(ReverseTunnelProto());
  ASSERT_OK(plain);
  EXPECT_EQ((*plain)->onboarding(), nullptr);
}

TEST_F(ReverseTunnelOnboardingConfigTest, ConfigDestructionStopsItsTunnels) {
  const Cleanup extension = installExtension();
  auto config = create(onboardingProto("%FILTER_STATE(node_id)%"));
  ASSERT_OK(config);
  const auto onboarding = (*config)->onboarding();
  config->reset();
  EXPECT_FALSE(onboarding->valid());
}

TEST_F(ReverseTunnelOnboardingConfigTest, AllowsOnlyVerifiedIdentityOperators) {
  const Cleanup extension = installExtension();
  for (const std::string format :
       {"%DYNAMIC_METADATA(envoy.filters.network.reverse_tunnel.jwt:sub)%",
        "%FILTER_STATE(node_id)%", "%FILTER_STATE(node_id:PLAIN)%"}) {
    auto config = create(onboardingProto(format));
    ASSERT_OK(config) << format;
    EXPECT_FALSE((*config)->requireValidatedPeer()) << format;
  }
  for (const std::string format :
       {"%DOWNSTREAM_PEER_URI_SAN%", "%DOWNSTREAM_PEER_DNS_SAN%", "%DOWNSTREAM_PEER_SUBJECT%"}) {
    auto config = create(onboardingProto(format));
    ASSERT_OK(config) << format;
    EXPECT_TRUE((*config)->requireValidatedPeer()) << format;
  }
}

TEST_F(ReverseTunnelOnboardingConfigTest, RefusesEveryOtherIdentityBinding) {
  const Cleanup extension = installExtension();
  for (const std::string format : {
           "%REQ(x-envoy-reverse-tunnel-node-id)%",
           "%REQ(x-node-id?x-envoy-reverse-tunnel-node-id)%",
           "%REQUEST_HEADER(x-envoy-reverse-tunnel-node-id)%",
           "%DOWNSTREAM_PEER_ISSUER%",
           "%DOWNSTREAM_REMOTE_ADDRESS%",
           "%DYNAMIC_METADATA(ns:key):10%",
           "%FILTER_STATE(node_id):10%",
           "%FILTER_STATE(node_id)%-suffix",
           "prefix-%FILTER_STATE(node_id)%",
           "%FILTER_STATE(a)%%FILTER_STATE(b)%",
           "static-node",
       }) {
    EXPECT_THAT(create(onboardingProto(format)),
                HasStatusMessage(testing::HasSubstr("needs validation.node_id_format")))
        << format;
  }
  // Forms the formatter itself refuses fail to load before the allowlist reads them.
  for (const std::string format :
       {"%XFCC_VALUE(uri)%", "%DOWNSTREAM_PEER_URI_SAN:10%", "%FILTER_STATE()%"}) {
    EXPECT_THAT(create(onboardingProto(format)),
                HasStatusMessage(testing::HasSubstr("Failed to parse node_id_format")))
        << format;
  }
  // No validation at all.
  EXPECT_THAT(create(onboardingProto("")),
              HasStatusMessage(testing::HasSubstr("needs validation.node_id_format")));
}

TEST_F(ReverseTunnelOnboardingConfigTest, TenantBindingNeedsTenantIsolation) {
  {
    const Cleanup extension = installExtension(/* tenant_isolation= */ false);
    EXPECT_THAT(create(onboardingProto("", "%FILTER_STATE(tenant_id)%")),
                HasStatusMessage(testing::HasSubstr("needs validation.node_id_format")));
  }
  const Cleanup extension = installExtension(/* tenant_isolation= */ true);
  // Under isolation the tenant must be bound, and a bound node alone is not enough.
  EXPECT_THAT(create(onboardingProto("%FILTER_STATE(node_id)%")),
              HasStatusMessage(testing::HasSubstr("needs validation.tenant_id_format")));
  {
    auto tenant_only = create(onboardingProto("", "%FILTER_STATE(tenant_id)%"));
    ASSERT_OK(tenant_only);
    EXPECT_TRUE((*tenant_only)->onboarding()->backoffByTenant());
  }
  auto both = create(onboardingProto("%FILTER_STATE(node_id)%", "%DOWNSTREAM_PEER_URI_SAN%"));
  ASSERT_OK(both);
  EXPECT_FALSE((*both)->onboarding()->backoffByTenant());
  EXPECT_TRUE((*both)->requireValidatedPeer());
}

TEST_F(ReverseTunnelOnboardingConfigTest, ConnectionLimitMustExceedTheFloor) {
  const Cleanup extension = installExtension(false, /* max_connections_per_node= */ 2);
  auto proto = onboardingProto("%FILTER_STATE(node_id)%");
  proto.set_enable_connection_limit(true);
  proto.mutable_onboarding()->mutable_min_idle_per_worker()->set_value(2);
  EXPECT_THAT(create(proto), HasStatusMessage(testing::HasSubstr(
                                 "needs max_connections_per_node above min_idle_per_worker")));
  proto.mutable_onboarding()->mutable_min_idle_per_worker()->set_value(1);
  EXPECT_OK(create(proto));
  // Without the limit any floor loads.
  proto.set_enable_connection_limit(false);
  proto.mutable_onboarding()->mutable_min_idle_per_worker()->set_value(5);
  EXPECT_OK(create(proto));
}

TEST_F(ReverseTunnelOnboardingConfigTest, RuntimeKeyMustBeSetAndOutsideRuntimeFeatures) {
  const Cleanup extension = installExtension();
  auto proto = onboardingProto("%FILTER_STATE(node_id)%");
  auto* enabled = proto.mutable_onboarding()->mutable_enabled();
  enabled->mutable_default_value()->set_value(true);
  // The flag is required.
  {
    auto without_flag = proto;
    without_flag.mutable_onboarding()->clear_enabled();
    EXPECT_THAT(create(without_flag),
                HasStatusMessage(testing::HasSubstr("needs an enabled.runtime_key")));
  }
  for (const std::string key :
       {"", "envoy.reloadable_features.reverse_tunnel_onboarding",
        "envoy.reloadable_features.FLAGS_envoy_quic_reverse_tunnel_onboarding",
        "envoy.restart_features.reverse_tunnel_onboarding"}) {
    enabled->set_runtime_key(key);
    EXPECT_THAT(create(proto), HasStatusMessage(testing::HasSubstr("needs an enabled.runtime_key")))
        << key;
  }
  enabled->set_runtime_key("reverse_tunnel.onboarding.enabled");
  auto config = create(proto);
  ASSERT_OK(config);
  EXPECT_TRUE((*config)->onboarding()->valid());
  EXPECT_TRUE((*config)->onboarding()->enabledByRuntime());
}

TEST_F(ReverseTunnelOnboardingConfigTest, RefusesCustomHandshake) {
  const Cleanup extension = installExtension();
  auto proto = onboardingProto("%FILTER_STATE(node_id)%");
  proto.mutable_custom_handshake()->set_name("envoy.reverse_tunnel.responder_handshake.http1");
  EXPECT_THAT(
      create(proto),
      HasStatusMessage("reverse_tunnel: onboarding cannot be set together with custom_handshake"));
}

TEST_F(ReverseTunnelOnboardingConfigTest, RefusesAClusterThatCannotOnboard) {
  const Cleanup extension = installExtension();
  const auto proto = onboardingProto("%FILTER_STATE(node_id)%");
  auto& cluster_manager = context_.server_factory_context_.cluster_manager_;

  EXPECT_CALL(cluster_manager, checkActiveStaticCluster(absl::string_view("responder")))
      .WillOnce(testing::Return(
          absl::InvalidArgumentError("gRPC client cluster 'responder' is not static")))
      .WillRepeatedly(testing::Return(absl::OkStatus()));
  EXPECT_THAT(create(proto),
              HasStatusMessage("reverse_tunnel: onboarding into cluster 'responder' needs an "
                               "active static cluster of that name"));

  envoy::extensions::clusters::reverse_connection::v3::ReverseConnectionClusterConfig no_opt_in;
  setClusterType(*responder_info_, no_opt_in);
  EXPECT_THAT(create(proto), HasStatusMessage(testing::HasSubstr(
                                 "needs a reverse connection cluster that sets onboarding")));

  // Another cluster type.
  setClusterType(*responder_info_, envoy::config::core::v3::KeepaliveSettings());
  EXPECT_THAT(create(proto), HasStatusMessage(testing::HasSubstr(
                                 "needs a reverse connection cluster that sets onboarding")));
  responder_info_->cluster_type_.reset();
  EXPECT_THAT(create(proto), HasStatusMessage(testing::HasSubstr(
                                 "needs a reverse connection cluster that sets onboarding")));
}

TEST_F(ReverseTunnelOnboardingConfigTest, RefusesASecondFilterChainOnOneClusterInOneListener) {
  const Cleanup extension = installExtension();
  const auto proto = onboardingProto("%FILTER_STATE(node_id)%");
  auto first = create(proto);
  ASSERT_OK(first);
  // The listener build's filter chains share its init manager.
  EXPECT_THAT(create(proto), HasStatusMessage(testing::HasSubstr(
                                 "a second filter chain of this listener onboards into cluster "
                                 "'responder'")));
  // Another listener, or another build of this one, loads. Of the configs that accepted a tunnel,
  // the newer onboards, whatever order they accept in.
  NiceMock<Server::Configuration::MockFactoryContext> other_listener;
  addResponder(other_listener);
  nameListener(other_listener, "listener.127.0.0.1_10001.");
  auto second = ReverseTunnelFilterConfig::create(proto, other_listener);
  ASSERT_OK(second);
  EXPECT_EQ((*first)->onTunnelAccepted(), 0);
  EXPECT_TRUE((*first)->onboarding()->valid());
  EXPECT_FALSE((*second)->onboarding()->valid());
  EXPECT_EQ((*second)->onTunnelAccepted(), 1);
  EXPECT_FALSE((*first)->onboarding()->valid());
  EXPECT_TRUE((*second)->onboarding()->valid());
  EXPECT_EQ((*first)->onTunnelAccepted(), 0);
  EXPECT_FALSE((*first)->onboarding()->valid());
  EXPECT_TRUE((*second)->onboarding()->valid());
}

TEST_F(ReverseTunnelOnboardingConfigTest, ClusterBindingOnThePeerCertificateNeedsValidation) {
  const Cleanup extension = installExtension();
  auto proto = onboardingProto("%FILTER_STATE(node_id)%");
  // Any binding that may read the peer certificate, alone, within a composite, through CEL or
  // through COALESCE, needs it validated. The CEL parser reads the server context's singleton.
  ScopedThreadLocalServerContextSetter server_context_setter(context_.server_factory_context_);
  for (const std::string format :
       {"%DOWNSTREAM_PEER_DNS_SAN%", "%DOWNSTREAM_PEER_EMAIL_SAN%",
        "cluster-%DOWNSTREAM_PEER_URI_SAN%", "%FILTER_STATE(cluster_id)%-%DOWNSTREAM_PEER_SUBJECT%",
        "%CEL(connection.dns_san_peer_certificate)%",
        R"(%COALESCE({"operators":["DOWNSTREAM_PEER_DNS_SAN"]})%)"}) {
    proto.mutable_validation()->set_cluster_id_format(format);
    auto config = create(proto);
    ASSERT_OK(config);
    EXPECT_TRUE((*config)->requireValidatedPeer()) << format;
  }
  proto.mutable_validation()->set_cluster_id_format("%FILTER_STATE(cluster_id)%");
  auto config = create(proto);
  ASSERT_OK(config);
  EXPECT_FALSE((*config)->requireValidatedPeer());
}

TEST_F(ReverseTunnelOnboardingConfigTest, RefusesAChainOutsideItsListener) {
  const Cleanup extension = installExtension();
  // A filter chain delivered by filter chain discovery has a prefix of its own.
  NiceMock<Server::Configuration::MockFactoryContext> fcds_chain;
  addResponder(fcds_chain);
  nameListener(fcds_chain, "filter_chain.reverse_tunnel_chain.");
  EXPECT_THAT(
      ReverseTunnelFilterConfig::create(onboardingProto("%FILTER_STATE(node_id)%"), fcds_chain),
      HasStatusMessage(testing::HasSubstr("not one delivered by filter chain discovery")));
  // The same chain without onboarding loads.
  EXPECT_OK(ReverseTunnelFilterConfig::create(ReverseTunnelProto(), fcds_chain));

  // A filter config built after its listener initialized.
  ON_CALL(context_.init_manager_, state())
      .WillByDefault(testing::Return(Init::Manager::State::Initialized));
  EXPECT_THAT(
      create(onboardingProto("%FILTER_STATE(node_id)%")),
      HasStatusMessage(testing::HasSubstr("not one delivered after the listener initialized")));
  ON_CALL(context_.init_manager_, state())
      .WillByDefault(testing::Return(Init::Manager::State::Initializing));
  EXPECT_THAT(
      create(onboardingProto("%FILTER_STATE(node_id)%")),
      HasStatusMessage(testing::HasSubstr("not one delivered after the listener initialized")));
}

TEST_F(ReverseTunnelOnboardingConfigTest, RefusesWithoutTheBootstrapExtension) {
  // No extension is installed in this test's acceptor.
  auto* acceptor =
      const_cast<Extensions::Bootstrap::ReverseConnection::ReverseTunnelAcceptor*>(getAcceptor());
  ASSERT_NE(acceptor, nullptr);
  auto* previous = acceptor->extension_;
  acceptor->extension_ = nullptr;
  EXPECT_THAT(create(onboardingProto("%FILTER_STATE(node_id)%")),
              HasStatusMessage(testing::HasSubstr(
                  "needs the upstream reverse_tunnel socket interface bootstrap extension")));
  // A filter config without onboarding still loads, and registers nowhere.
  auto plain = create(ReverseTunnelProto());
  ASSERT_OK(plain);
  EXPECT_EQ((*plain)->onTunnelAccepted(), 0);
  acceptor->extension_ = previous;
}

} // namespace
} // namespace ReverseTunnel
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
