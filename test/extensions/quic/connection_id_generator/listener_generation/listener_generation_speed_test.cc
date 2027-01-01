#include <optional>
#include <string>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/assert.h"
#include "source/common/quic/envoy_deterministic_connection_id_generator.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/listener_generation.h"

#include "benchmark/benchmark.h"
#include "quiche/quic/core/crypto/quic_random.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {
namespace {

class ListenerGeneration : public Factory {
public:
  ListenerGeneration()
      : Factory("", 0, /*masked=*/true, nullptr, *quic::QuicRandom::GetInstance()) {}
};

// Each connection id is generated from the previous one, as a connection does.
template <class FactoryType> void generateNextConnectionId(benchmark::State& state) {
  FactoryType factory;
  QuicConnectionIdGeneratorPtr generator = factory.createQuicConnectionIdGenerator(0);
  quic::QuicConnectionId connection_id(std::string(LISTENER_GENERATION_CID_LENGTH, 'a'));
  for ([[maybe_unused]] auto _ : state) {
    const std::optional<quic::QuicConnectionId> next =
        generator->GenerateNextConnectionId(connection_id);
    RELEASE_ASSERT(next.has_value(), "no connection id generated");
    connection_id = *next;
    benchmark::DoNotOptimize(connection_id);
  }
}
BENCHMARK_TEMPLATE(generateNextConnectionId, EnvoyDeterministicConnectionIdGeneratorFactory);
BENCHMARK_TEMPLATE(generateNextConnectionId, ListenerGeneration);

// Runs for every packet a worker receives.
template <class FactoryType> void selectWorker(benchmark::State& state) {
  FactoryType factory;
  QuicConnectionIdWorkerSelector selector = factory.getCompatibleConnectionIdWorkerSelector(8);
  Buffer::OwnedImpl packet(std::string(1, '\x40') +
                           std::string(LISTENER_GENERATION_CID_LENGTH, 'a') +
                           std::string(1200, '\0'));
  for ([[maybe_unused]] auto _ : state) {
    benchmark::DoNotOptimize(selector(packet, 0));
  }
}
BENCHMARK_TEMPLATE(selectWorker, EnvoyDeterministicConnectionIdGeneratorFactory);
BENCHMARK_TEMPLATE(selectWorker, ListenerGeneration);

} // namespace
} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
