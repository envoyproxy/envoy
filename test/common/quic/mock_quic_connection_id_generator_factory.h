#pragma once

#include <memory>
#include <string>

#include "source/common/protobuf/protobuf.h"
#include "source/common/quic/envoy_quic_connection_id_generator_factory.h"

#include "test/common/config/dummy_config.pb.h"

#include "gmock/gmock.h"

namespace Envoy {
namespace Quic {

class MockEnvoyQuicConnectionIdGeneratorFactory : public EnvoyQuicConnectionIdGeneratorFactory {
public:
  MOCK_METHOD(QuicConnectionIdGeneratorPtr, createQuicConnectionIdGenerator,
              (uint32_t worker_index), (override));
  MOCK_METHOD((absl::StatusOr<Network::Socket::OptionConstSharedPtr>),
              createCompatibleLinuxBpfSocketOption, (uint32_t concurrency), (override));
  MOCK_METHOD(QuicConnectionIdWorkerSelector, getCompatibleConnectionIdWorkerSelector,
              (uint32_t concurrency), (override));
  MOCK_METHOD(absl::Status, registerWorkerSocket,
              (uint32_t worker_index, const Network::Socket& socket), (override));
};

class MockEnvoyQuicConnectionIdGeneratorConfigFactory
    : public EnvoyQuicConnectionIdGeneratorConfigFactory {
public:
  MockEnvoyQuicConnectionIdGeneratorConfigFactory() {
    // Mirror the base class, which delegates to createQuicConnectionIdGeneratorFactory().
    ON_CALL(*this, createQuicConnectionIdGeneratorFactoryForReuseportGroup)
        .WillByDefault([this](const Protobuf::Message& config,
                              Server::Configuration::FactoryContext& context,
                              Network::ListenSocketFactory&)
                           -> absl::StatusOr<EnvoyQuicConnectionIdGeneratorFactoryPtr> {
          return createQuicConnectionIdGeneratorFactory(config, context.messageValidationVisitor(),
                                                        context);
        });
  }

  std::string name() const override { return "envoy.quic.mock_connection_id_generator"; }

  bool isStateful() const override { return is_stateful_; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<test::common::config::DummyConfig>();
  }

  MOCK_METHOD(EnvoyQuicConnectionIdGeneratorFactoryPtr, createQuicConnectionIdGeneratorFactory,
              (const Protobuf::Message&, ProtobufMessage::ValidationVisitor&,
               Server::Configuration::FactoryContext&),
              (override));

  MOCK_METHOD(absl::StatusOr<EnvoyQuicConnectionIdGeneratorFactoryPtr>,
              createQuicConnectionIdGeneratorFactoryForReuseportGroup,
              (const Protobuf::Message&, Server::Configuration::FactoryContext&,
               Network::ListenSocketFactory&),
              (override));

  bool is_stateful_{false};
};

} // namespace Quic
} // namespace Envoy
