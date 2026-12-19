#include "source/extensions/quic/connection_id_generator/listener_generation/config.h"

#include <sys/stat.h>

#include <filesystem>

#include "envoy/common/exception.h"
#include "envoy/extensions/quic/connection_id_generator/listener_generation/v3/listener_generation.pb.h"
#include "envoy/extensions/quic/connection_id_generator/listener_generation/v3/listener_generation.pb.validate.h"
#include "envoy/server/hot_restart.h"
#include "envoy/server/options.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/common/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/listener_generation.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/routing_config.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {
namespace {

constexpr char kDefaultBpffsPinDir[] = "/sys/fs/bpf/envoy";

} // namespace

ProtobufTypes::MessagePtr ConfigFactory::createEmptyConfigProto() {
  return std::make_unique<
      envoy::extensions::quic::connection_id_generator::listener_generation::v3::Config>();
}

EnvoyQuicConnectionIdGeneratorFactoryPtr
ConfigFactory::createQuicConnectionIdGeneratorFactory(const Protobuf::Message&,
                                                      ProtobufMessage::ValidationVisitor&,
                                                      Server::Configuration::FactoryContext&) {
  throwEnvoyExceptionOrPanic("envoy.quic.connection_id_generator.listener_generation requires "
                             "envoy.restart_features.defer_worker_routing_init to be enabled");
}

absl::StatusOr<EnvoyQuicConnectionIdGeneratorFactoryPtr>
ConfigFactory::createQuicConnectionIdGeneratorFactoryForReuseportGroup(
    const Protobuf::Message& proto_message, Server::Configuration::FactoryContext& context,
    Network::ListenSocketFactory& listen_socket_factory) {
  const auto& config = MessageUtil::downcastAndValidate<
      const envoy::extensions::quic::connection_id_generator::listener_generation::v3::Config&>(
      proto_message, context.messageValidationVisitor());
  const bool masked = !config.unmasked_connection_ids();

  const uint32_t concurrency = context.serverFactoryContext().options().concurrency();
  if (concurrency > LISTENER_GENERATION_MAX_WORKERS) {
    return absl::InvalidArgumentError(
        fmt::format("listener_generation supports at most {} workers, got {}",
                    LISTENER_GENERATION_MAX_WORKERS, concurrency));
  }

  // Validation and init_only run no workers, and must not take over the reuseport group of an
  // instance serving the address.
  if (context.serverFactoryContext().options().mode() != Server::Mode::Serve) {
    return std::make_unique<Factory>(std::filesystem::path(), /*restart_epoch=*/0, masked,
                                     /*bpf=*/nullptr, *quic::QuicRandom::GetInstance());
  }

  const Network::Address::Instance& address = *listen_socket_factory.localAddress();
  const std::filesystem::path network_namespace =
      address.networkNamespace().value_or("/proc/self/ns/net");

  struct stat network_namespace_stat;
  if (const Api::SysCallIntResult result =
          Api::OsSysCallsSingleton::get().stat(network_namespace.c_str(), &network_namespace_stat);
      result.return_value_ < 0) {
    return absl::FailedPreconditionError(fmt::format(
        "stat({}) failed: {}", network_namespace.string(), errorDetails(result.errno_)));
  }
  const std::filesystem::path pin_dir =
      config.bpffs_pin_dir().empty() ? kDefaultBpffsPinDir : config.bpffs_pin_dir();

  // The base ID in effect, which Options::baseId() isn't with --use-dynamic-base-id.
  return std::make_unique<Factory>(makePinPath(pin_dir,
                                               context.serverFactoryContext().hotRestart().baseId(),
                                               network_namespace_stat.st_ino, address),
                                   context.serverFactoryContext().options().restartEpoch(), masked,
                                   std::make_unique<BpfImpl>(), *quic::QuicRandom::GetInstance());
}

REGISTER_FACTORY(ConfigFactory, EnvoyQuicConnectionIdGeneratorConfigFactory);

} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
