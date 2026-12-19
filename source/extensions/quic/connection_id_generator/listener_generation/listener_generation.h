#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

#include "envoy/network/address.h"

#include "source/common/common/logger.h"
#include "source/common/quic/envoy_quic_connection_id_generator_factory.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/bpf.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/routing_config.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/scoped_fd.h"

#include "absl/base/call_once.h"
#include "quiche/quic/core/connection_id_generator.h"
#include "quiche/quic/core/crypto/quic_random.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {

// See docs/root/intro/arch_overview/http/http3_listener_generation.rst.
class ListenerGenerationConnectionIdGenerator : public quic::ConnectionIdGeneratorInterface {
public:
  // Without a key the generation and worker index aren't masked.
  ListenerGenerationConnectionIdGenerator(quic::QuicRandom& random, std::optional<cid_key> key,
                                          uint8_t generation, uint8_t worker_index);

  std::optional<quic::QuicConnectionId>
  GenerateNextConnectionId(const quic::QuicConnectionId& original) override;
  std::optional<quic::QuicConnectionId>
  MaybeReplaceConnectionId(const quic::QuicConnectionId& original,
                           const quic::ParsedQuicVersion& version) override;
  uint8_t ConnectionIdLength(uint8_t) const override { return LISTENER_GENERATION_CID_LENGTH; }
  bool IsEncrypted() const override { return false; }

private:
  const std::optional<cid_key> key_;
  const uint8_t generation_;
  const uint8_t worker_index_;
  const cid_key counter_key_;
  uint64_t counter_{0};
};

// <dir>/<base_id>/net:[<network namespace inode>]/<address>
// Dots in the address are replaced by underscores because bpf fs rejects names containing dots, see
// bpf_lookup() in the kernel's kernel/bpf/inode.c.
std::filesystem::path makePinPath(const std::filesystem::path& dir, uint64_t base_id,
                                  uint64_t network_namespace_inode,
                                  const Network::Address::Instance& address);

class Factory : public EnvoyQuicConnectionIdGeneratorFactory,
                public Logger::Loggable<Logger::Id::quic> {
public:
  // Without bpf the factory is inert: it attaches, pins and publishes nothing.
  Factory(std::filesystem::path pin_dir, uint64_t restart_epoch, bool masked, BpfPtr bpf,
          quic::QuicRandom& random);

  // EnvoyQuicConnectionIdGeneratorFactory.
  absl::StatusOr<Network::Socket::OptionConstSharedPtr>
  createCompatibleLinuxBpfSocketOption(uint32_t concurrency) override;
  absl::Status registerWorkerSocket(uint32_t worker_index, const Network::Socket& socket) override;
  QuicConnectionIdGeneratorPtr createQuicConnectionIdGenerator(uint32_t worker_index) override;
  QuicConnectionIdWorkerSelector
  getCompatibleConnectionIdWorkerSelector(uint32_t concurrency) override;

private:
  struct RoutingProgram {
    ScopedFd prog_fd_;
    ScopedFd generations_map_fd_;
    ScopedFd routing_map_fd_;
    ScopedFd cid_key_map_fd_;
  };

  // The program shared by the instances serving the address, and the routing config they
  // published.
  struct SharedProgram {
    RoutingProgram program_;
    routing_config published_routing_;
  };

  bool isInert() const;
  // Loads the program, with nothing published in its routing map and a random connection id key.
  absl::StatusOr<RoutingProgram> loadProgram() const;
  absl::Status pinProgram(const RoutingProgram& program) const;
  absl::StatusOr<RoutingProgram> getPinnedProgram() const;
  absl::Status replacePinnedProgram(const RoutingProgram& program) const;
  // Adopts the pinned program, or replaces pins of another version that no generation uses with a
  // loaded program. NotFound without pins.
  absl::StatusOr<SharedProgram> adoptPinnedProgram() const;
  // Returns the shared program and the routing config published in it. Loads the program only if
  // none is pinned or the pinned one is stale.
  absl::StatusOr<SharedProgram> pinOrAdoptProgram() const;
  // An exclusive flock on pin_dir_, held until the returned fd is closed.
  absl::StatusOr<ScopedFd> lockPinDir() const;
  absl::StatusOr<bool> isGenerationInUse(const std::filesystem::path& generation_pin) const;
  // Whether any pinned generation has sockets, checked from newest back.
  absl::StatusOr<bool> isAnyGenerationInUse(uint8_t newest) const;
  absl::Status initialize();
  // Pins worker_sockets_map_fd_ as the first free generation from first on and inserts it into the
  // generations map. Returns the claimed generation.
  absl::StatusOr<uint8_t> claimGeneration(uint8_t first) const;
  // Writes generation_ and concurrency_ to the routing map, unless a later hot restart epoch
  // published a generation that still serves.
  absl::Status publishGeneration() const;

  const std::filesystem::path pin_dir_;
  const uint32_t restart_epoch_;
  const bool masked_;
  const BpfPtr bpf_;
  quic::QuicRandom& random_;
  // The program attached to the sockets: loaded by this instance, or adopted from the pins.
  RoutingProgram program_;
  // The program's connection id key when masked, zero until initialized.
  std::optional<cid_key> key_;
  // This instance's sockets by worker index, inserted into the generations map as generation_.
  ScopedFd worker_sockets_map_fd_;
  uint32_t concurrency_{0};
  // The claimed generation. Before the claim, the first one to try.
  uint8_t generation_{0};
  // Whether the generation is published once its sockets are registered, or once a worker started.
  // The first instance of a reuseport group must publish immediately.
  bool publish_on_register_{false};
  uint32_t registered_workers_{0};
  absl::once_flag publish_once_;
};

} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
