#include "envoy/extensions/quic/connection_id_generator/listener_generation/v3/listener_generation.pb.h"

#include "source/common/network/address_impl.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/config.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/routing_config.h"

#include "test/mocks/network/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {
namespace {

using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

class ListenerGenerationConfigTest : public testing::Test {
protected:
  void setAddress(const std::string& network_namespace) {
    address_ = std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 443, nullptr,
                                                                network_namespace);
    ON_CALL(listen_socket_factory_, localAddress()).WillByDefault(ReturnRef(address_));
  }

  absl::StatusOr<EnvoyQuicConnectionIdGeneratorFactoryPtr> create() {
    return config_factory_.createQuicConnectionIdGeneratorFactoryForReuseportGroup(
        config_, context_, listen_socket_factory_);
  }

  ConfigFactory config_factory_;
  envoy::extensions::quic::connection_id_generator::listener_generation::v3::Config config_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
  NiceMock<Network::MockListenSocketFactory> listen_socket_factory_;
  Network::Address::InstanceConstSharedPtr address_;
};

TEST_F(ListenerGenerationConfigTest, ServeModeNamesPinAfterNetworkNamespace) {
  setAddress(TestEnvironment::writeStringToFileForTest("netns", ""));
  EXPECT_CALL(context_.server_factory_context_.hot_restart_, baseId()).WillOnce(Return(7));
  EXPECT_OK(create());
}

TEST_F(ListenerGenerationConfigTest, MissingNetworkNamespaceFails) {
  setAddress(TestEnvironment::temporaryPath("missing_netns"));
  EXPECT_THAT(create(), StatusHelpers::HasStatusCode(absl::StatusCode::kFailedPrecondition));
}

class ListenerGenerationConfigModeTest : public ListenerGenerationConfigTest,
                                         public testing::WithParamInterface<Server::Mode> {};

INSTANTIATE_TEST_SUITE_P(WithoutWorkers, ListenerGenerationConfigModeTest,
                         testing::Values(Server::Mode::Validate, Server::Mode::InitOnly));

// Leaves the reuseport group of an instance serving the address alone.
TEST_P(ListenerGenerationConfigModeTest, LeavesKernelAlone) {
  setAddress(TestEnvironment::temporaryPath("missing_netns"));
  ON_CALL(context_.server_factory_context_.options_, mode()).WillByDefault(Return(GetParam()));
  absl::StatusOr<EnvoyQuicConnectionIdGeneratorFactoryPtr> factory = create();
  ASSERT_OK(factory);
  EXPECT_OK((*factory)->createCompatibleLinuxBpfSocketOption(/*concurrency=*/2));
}

TEST_F(ListenerGenerationConfigTest, TooManyWorkersFails) {
  setAddress(TestEnvironment::writeStringToFileForTest("netns", ""));
  context_.server_factory_context_.options_.concurrency_ = LISTENER_GENERATION_MAX_WORKERS + 1;
  EXPECT_THAT(create(), StatusHelpers::HasStatusCode(absl::StatusCode::kInvalidArgument));
}

TEST_F(ListenerGenerationConfigTest, RejectsRelativePinDir) {
  setAddress(TestEnvironment::writeStringToFileForTest("netns", ""));
  config_.set_bpffs_pin_dir("relative/dir");
  EXPECT_THROW_WITH_REGEX(create().IgnoreError(), EnvoyException, "BpffsPinDir");
}

TEST_F(ListenerGenerationConfigTest, RequiresDeferredWorkerRouting) {
  EXPECT_THROW_WITH_REGEX(config_factory_.createQuicConnectionIdGeneratorFactory(
                              config_, context_.messageValidationVisitor(), context_),
                          EnvoyException,
                          "requires envoy.restart_features.defer_worker_routing_init");
}

} // namespace
} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
