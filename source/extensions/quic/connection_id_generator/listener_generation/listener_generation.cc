#include "source/extensions/quic/connection_id_generator/listener_generation/listener_generation.h"

#include <cerrno>

#include "envoy/common/exception.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/common/assert.h"
#include "source/common/common/safe_memcpy.h"
#include "source/common/network/socket_option_impl.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/routing_config.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "openssl/siphash.h"

#ifdef __linux__
#include "source/extensions/quic/connection_id_generator/listener_generation/route_bpf_embedded.h"
#endif

#ifndef WIN32
#include <fcntl.h>
#include <sys/file.h>
#endif

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {
namespace {

static_assert(LISTENER_GENERATION_NUM_GENERATIONS == UINT8_MAX + 1);
static_assert(sizeof(routing_config) == 12);
static_assert(sizeof(cid_key) == 2 * sizeof(uint64_t));
static_assert(LISTENER_GENERATION_MAX_WORKERS - 1 <= UINT8_MAX);
static_assert(LISTENER_GENERATION_CID_RANDOM_LENGTH == sizeof(uint64_t));

constexpr char kProgramName[] = "listener_generation_select_socket";
constexpr char kProgramPin[] = "prog";
constexpr char kGenerationsMap[] = "generations";
constexpr char kRoutingMap[] = "routing";
constexpr char kCidKeyMap[] = "cid_key";
// Worker socket maps are pinned as generation_<N> too. The generations map yields only map ids, and
// opening a map by id needs CAP_SYS_ADMIN, while opening a pin needs only CAP_BPF.
constexpr char kGenerationPinPrefix[] = "generation_";
constexpr uint32_t kRoutingKey = 0;
constexpr uint32_t kCidKeyIndex = 0;

routing_config createEmptyRoutingConfig(bool masked) {
  return {.generation = 0,
          .version = LISTENER_GENERATION_VERSION,
          .published = 0,
          .last_worker_index = 0,
          .restart_epoch = 0,
          .masked = masked,
          .reserved = {}};
}

absl::Span<const uint8_t> embeddedRoutingProgram() {
#ifdef __linux__
  return {route_bpf_data, route_bpf_data_len};
#else
  return {};
#endif
}

// Leaves the sockets of an inert factory alone.
class NoopSocketOption : public Network::Socket::Option {
public:
  bool setOption(Network::Socket&,
                 envoy::config::core::v3::SocketOption::SocketState) const override {
    return true;
  }
  void hashKey(std::vector<uint8_t>&) const override {}
  std::optional<Details>
  getOptionDetails(const Network::Socket&,
                   envoy::config::core::v3::SocketOption::SocketState) const override {
    return std::nullopt;
  }
  bool isSupported() const override { return true; }
};

uint64_t sipHash24(const cid_key& key, const uint8_t* cid) {
  const uint64_t k[2] = {key.k[0], key.k[1]};
  return SIPHASH_24(k, cid, LISTENER_GENERATION_CID_RANDOM_LENGTH);
}

} // namespace

ListenerGenerationConnectionIdGenerator::ListenerGenerationConnectionIdGenerator(
    quic::QuicRandom& random, std::optional<cid_key> key, uint8_t generation, uint8_t worker_index)
    : key_(key), generation_(generation), worker_index_(worker_index),
      counter_key_{{random.RandUint64(), random.RandUint64()}} {}

std::optional<quic::QuicConnectionId>
ListenerGenerationConnectionIdGenerator::GenerateNextConnectionId(const quic::QuicConnectionId&) {
  uint8_t cid[LISTENER_GENERATION_CID_LENGTH];
  // Unpredictable without counter_key_, and much cheaper than RandBytes().
  const uint64_t random = sipHash24(counter_key_, reinterpret_cast<const uint8_t*>(&counter_));
  ++counter_;
  safeMemcpyUnsafeDst(cid, &random);
  const uint64_t mask =
      key_.has_value() ? LISTENER_GENERATION_CID_MASK(listener_generation_cid_hash(&*key_, cid))
                       : 0;
  cid[LISTENER_GENERATION_CID_GENERATION_OFFSET] = static_cast<uint8_t>(generation_ ^ (mask >> 8));
  cid[LISTENER_GENERATION_CID_WORKER_OFFSET] = static_cast<uint8_t>(worker_index_ ^ mask);
  return quic::QuicConnectionId(reinterpret_cast<const char*>(cid), sizeof(cid));
}

std::optional<quic::QuicConnectionId>
ListenerGenerationConnectionIdGenerator::MaybeReplaceConnectionId(
    const quic::QuicConnectionId& original, const quic::ParsedQuicVersion& version) {
  if (!version.IsIetfQuic()) {
    return std::nullopt;
  }
  return GenerateNextConnectionId(original);
}

std::filesystem::path makePinPath(const std::filesystem::path& dir, uint64_t base_id,
                                  uint64_t network_namespace_inode,
                                  const Network::Address::Instance& address) {
  return dir / std::to_string(base_id) / fmt::format("net:[{}]", network_namespace_inode) /
         absl::StrReplaceAll(address.asString(), {{".", "_"}});
}

Factory::Factory(std::filesystem::path pin_dir, uint64_t restart_epoch, bool masked, BpfPtr bpf,
                 quic::QuicRandom& random)
    : pin_dir_(std::move(pin_dir)), restart_epoch_(static_cast<uint32_t>(restart_epoch)),
      masked_(masked), bpf_(std::move(bpf)), random_(random),
      key_(masked ? std::make_optional<cid_key>() : std::nullopt) {}

bool Factory::isInert() const { return bpf_ == nullptr; }

absl::StatusOr<Factory::RoutingProgram> Factory::loadProgram() const {
  absl::StatusOr<Bpf::Object> loaded = bpf_->loadObject(embeddedRoutingProgram(), kProgramName,
                                                        {kGenerationsMap, kRoutingMap, kCidKeyMap});
  RETURN_IF_NOT_OK_REF(loaded.status());
  RoutingProgram program{std::move(loaded->program_), std::move(loaded->maps_[0]),
                         std::move(loaded->maps_[1]), std::move(loaded->maps_[2])};
  // Writes the config and key before the program can be pinned.
  RETURN_IF_NOT_OK(
      bpf_->update(program.routing_map_fd_.fd(), kRoutingKey, createEmptyRoutingConfig(masked_)));
  cid_key key;
  random_.RandBytes(&key, sizeof(key));
  RETURN_IF_NOT_OK(bpf_->update(program.cid_key_map_fd_.fd(), kCidKeyIndex, key));
  return program;
}

absl::Status Factory::pinProgram(const RoutingProgram& program) const {
  return bpf_->pinAll(pin_dir_, {{kGenerationsMap, program.generations_map_fd_.fd()},
                                 {kRoutingMap, program.routing_map_fd_.fd()},
                                 {kCidKeyMap, program.cid_key_map_fd_.fd()},
                                 {kProgramPin, program.prog_fd_.fd()}});
}

absl::StatusOr<Factory::RoutingProgram> Factory::getPinnedProgram() const {
  absl::StatusOr<ScopedFd> program = bpf_->getPinned(pin_dir_ / kProgramPin);
  RETURN_IF_NOT_OK_REF(program.status());
  absl::StatusOr<ScopedFd> generations = bpf_->getPinned(pin_dir_ / kGenerationsMap);
  RETURN_IF_NOT_OK_REF(generations.status());
  absl::StatusOr<ScopedFd> routing = bpf_->getPinned(pin_dir_ / kRoutingMap);
  RETURN_IF_NOT_OK_REF(routing.status());
  absl::StatusOr<ScopedFd> key = bpf_->getPinned(pin_dir_ / kCidKeyMap);
  RETURN_IF_NOT_OK_REF(key.status());
  return RoutingProgram{std::move(*program), std::move(*generations), std::move(*routing),
                        std::move(*key)};
}

absl::Status Factory::replacePinnedProgram(const RoutingProgram& program) const {
  RETURN_IF_NOT_OK(bpf_->unpin(pin_dir_));
  return pinProgram(program);
}

absl::StatusOr<Factory::SharedProgram> Factory::adoptPinnedProgram() const {
  absl::StatusOr<RoutingProgram> pinned = getPinnedProgram();
  RETURN_IF_NOT_OK_REF(pinned.status());

  const absl::StatusOr<routing_config> routing =
      bpf_->lookup<routing_config>(pinned->routing_map_fd_.fd(), kRoutingKey);
  RETURN_IF_NOT_OK_REF(routing.status());
  const bool pinned_masked = routing->masked != 0;
  if (routing->version == LISTENER_GENERATION_VERSION && pinned_masked == masked_) {
    return SharedProgram{std::move(*pinned), *routing};
  }
  // Replacing it would misroute the connections of any instance still using it.
  const absl::StatusOr<bool> in_use = isAnyGenerationInUse(routing->generation);
  RETURN_IF_NOT_OK_REF(in_use.status());
  if (*in_use) {
    return absl::FailedPreconditionError(fmt::format(
        "the routing program pinned at {} (version {}, masked {}) differs from this one "
        "(version {}, masked {}) and is in use, changing it requires a full restart",
        pin_dir_.string(), routing->version, pinned_masked, LISTENER_GENERATION_VERSION, masked_));
  }
  absl::StatusOr<RoutingProgram> loaded = loadProgram();
  RETURN_IF_NOT_OK_REF(loaded.status());
  RETURN_IF_NOT_OK(replacePinnedProgram(*loaded));
  return SharedProgram{std::move(*loaded), createEmptyRoutingConfig(masked_)};
}

absl::StatusOr<Factory::SharedProgram> Factory::pinOrAdoptProgram() const {
  absl::StatusOr<SharedProgram> adopted = adoptPinnedProgram();
  if (!absl::IsNotFound(adopted.status())) {
    return adopted;
  }
  absl::StatusOr<RoutingProgram> loaded = loadProgram();
  RETURN_IF_NOT_OK_REF(loaded.status());
  const absl::Status pin_status = pinProgram(*loaded);
  if (absl::IsAlreadyExists(pin_status)) {
    // Pinned by another instance meanwhile.
    return adoptPinnedProgram();
  }
  RETURN_IF_NOT_OK(pin_status);
  return SharedProgram{std::move(*loaded), createEmptyRoutingConfig(masked_)};
}

absl::StatusOr<ScopedFd> Factory::lockPinDir() const {
#ifdef WIN32
  return absl::UnimplementedError(absl::StrCat("flock ", pin_dir_.string()));
#else
  Api::OsSysCalls& os_sys_calls = Api::OsSysCallsSingleton::get();
  const Api::SysCallIntResult opened = os_sys_calls.open(pin_dir_.c_str(), O_RDONLY | O_CLOEXEC);
  if (opened.return_value_ < 0) {
    return absl::ErrnoToStatus(opened.errno_, absl::StrCat("open ", pin_dir_.string()));
  }
  ScopedFd fd(opened.return_value_);
  Api::SysCallIntResult locked;
  do {
    locked = os_sys_calls.flock(fd.fd(), LOCK_EX);
  } while (locked.return_value_ < 0 && locked.errno_ == EINTR);
  if (locked.return_value_ < 0) {
    return absl::ErrnoToStatus(locked.errno_, absl::StrCat("flock ", pin_dir_.string()));
  }
  return fd;
#endif
}

absl::StatusOr<bool> Factory::isGenerationInUse(const std::filesystem::path& generation_pin) const {
  const absl::StatusOr<ScopedFd> workers = bpf_->getPinned(generation_pin);
  if (absl::IsNotFound(workers.status())) {
    return false;
  }

  RETURN_IF_NOT_OK_REF(workers.status());

  for (uint32_t worker_index = 0; worker_index < LISTENER_GENERATION_MAX_WORKERS; ++worker_index) {
    const absl::StatusOr<uint64_t> socket_cookie =
        bpf_->lookup<uint64_t>(workers->fd(), worker_index);

    if (socket_cookie.ok()) {
      return true;
    }
    if (!absl::IsNotFound(socket_cookie.status())) {
      return socket_cookie.status();
    }
  }

  return false;
}

absl::StatusOr<bool> Factory::isAnyGenerationInUse(uint8_t newest) const {
  uint8_t generation = newest;
  for (uint32_t i = 0; i < LISTENER_GENERATION_NUM_GENERATIONS; ++i, --generation) {
    const absl::StatusOr<bool> in_use =
        isGenerationInUse(pin_dir_ / absl::StrCat(kGenerationPinPrefix, generation));
    RETURN_IF_NOT_OK_REF(in_use.status());
    if (*in_use) {
      return true;
    }
  }
  return false;
}

absl::Status Factory::initialize() {
  absl::StatusOr<SharedProgram> shared = pinOrAdoptProgram();
  RETURN_IF_NOT_OK_REF(shared.status());
  program_ = std::move(shared->program_);
  const routing_config current_routing_config = shared->published_routing_;

  if (key_.has_value()) {
    const absl::StatusOr<cid_key> key =
        bpf_->lookup<cid_key>(program_.cid_key_map_fd_.fd(), kCidKeyIndex);
    RETURN_IF_NOT_OK_REF(key.status());
    key_ = *key;
  }

  generation_ = current_routing_config.generation + 1;

  absl::StatusOr<ScopedFd> workers =
      bpf_->createReuseportSockArray(LISTENER_GENERATION_MAX_WORKERS, sizeof(uint64_t), "workers");
  RETURN_IF_NOT_OK_REF(workers.status());
  worker_sockets_map_fd_ = std::move(*workers);

  // Not only the published generation: a later one may have published and exited while an earlier
  // one still accepts.
  const absl::StatusOr<bool> in_use = isAnyGenerationInUse(current_routing_config.generation);
  RETURN_IF_NOT_OK_REF(in_use.status());
  publish_on_register_ = !*in_use;
  return absl::OkStatus();
}

absl::StatusOr<uint8_t> Factory::claimGeneration(uint8_t first) const {
  uint8_t generation = first;
  // Two instances claiming at once could both find a generation stale, and one would unpin the
  // other's fresh pin: both would own it. The lock serializes the check, unpin and pin. A map only
  // empties once its sockets close, so a check under the lock never sees a used one empty.
  const absl::StatusOr<ScopedFd> lock = lockPinDir();
  RETURN_IF_NOT_OK_REF(lock.status());
  uint32_t attempt = 0;
  for (; attempt < LISTENER_GENERATION_NUM_GENERATIONS; ++attempt, ++generation) {
    const std::filesystem::path generation_pin =
        pin_dir_ / absl::StrCat(kGenerationPinPrefix, generation);
    absl::Status pin_status = bpf_->pin(worker_sockets_map_fd_.fd(), generation_pin);
    if (absl::IsAlreadyExists(pin_status)) {
      const absl::StatusOr<bool> in_use = isGenerationInUse(generation_pin);
      RETURN_IF_NOT_OK_REF(in_use.status());
      if (*in_use) {
        continue;
      }
      RETURN_IF_NOT_OK(bpf_->unpin(generation_pin));
      pin_status = bpf_->pin(worker_sockets_map_fd_.fd(), generation_pin);
      if (absl::IsAlreadyExists(pin_status)) {
        continue;
      }
    }
    RETURN_IF_NOT_OK(pin_status);
    break;
  }
  if (attempt == LISTENER_GENERATION_NUM_GENERATIONS) {
    return absl::ResourceExhaustedError(
        fmt::format("all generations pinned at {} are in use", pin_dir_.string()));
  }
  RETURN_IF_NOT_OK(bpf_->update(program_.generations_map_fd_.fd(),
                                static_cast<uint32_t>(generation),
                                static_cast<uint32_t>(worker_sockets_map_fd_.fd())));
  return generation;
}

absl::Status Factory::publishGeneration() const {
  routing_config config = createEmptyRoutingConfig(masked_);
  config.generation = generation_;
  config.published = 1;
  config.last_worker_index = static_cast<uint8_t>(concurrency_ - 1);
  config.restart_epoch = restart_epoch_;
  const absl::StatusOr<ScopedFd> lock = lockPinDir();
  RETURN_IF_NOT_OK_REF(lock.status());
  const absl::StatusOr<routing_config> current =
      bpf_->lookup<routing_config>(program_.routing_map_fd_.fd(), kRoutingKey);
  RETURN_IF_NOT_OK_REF(current.status());
  if (current->published && current->restart_epoch > restart_epoch_) {
    const absl::StatusOr<bool> in_use =
        isGenerationInUse(pin_dir_ / absl::StrCat(kGenerationPinPrefix, current->generation));
    RETURN_IF_NOT_OK_REF(in_use.status());
    if (*in_use) {
      ENVOY_LOG(info, "listener_generation: not publishing generation {}, hot restart epoch {} did",
                generation_, current->restart_epoch);
      return absl::OkStatus();
    }
  }
  return bpf_->update(program_.routing_map_fd_.fd(), kRoutingKey, config);
}

absl::StatusOr<Network::Socket::OptionConstSharedPtr>
Factory::createCompatibleLinuxBpfSocketOption(uint32_t concurrency) {
  ASSERT(concurrency <= LISTENER_GENERATION_MAX_WORKERS);
  concurrency_ = concurrency;
  if (isInert()) {
    return std::make_shared<NoopSocketOption>();
  }
  if (const absl::Status status = initialize(); !status.ok()) {
    // UnimplementedError would make the listener fall back to user space routing.
    // In order to return UnimplementedError here, we would first have to implement passing of
    // packets between listener instances in user space. Doing so would fix some of the edge cases
    // outlined in docs/root/intro/arch_overview/http/http3_listener_generation.rst.
    return absl::IsUnimplemented(status) ? absl::FailedPreconditionError(status.message()) : status;
  }
  return std::make_shared<Network::SocketOptionImpl>(
      envoy::config::core::v3::SocketOption::STATE_BOUND, ENVOY_ATTACH_REUSEPORT_EBPF,
      static_cast<int>(program_.prog_fd_.fd()));
}

absl::Status Factory::registerWorkerSocket(uint32_t worker_index, const Network::Socket& socket) {
  if (isInert()) {
    return absl::OkStatus();
  }
  ASSERT(worker_sockets_map_fd_.isValid());
  RETURN_IF_NOT_OK(bpf_->update(worker_sockets_map_fd_.fd(), worker_index,
                                static_cast<uint64_t>(socket.ioHandle().fdDoNotUse())));
  if (registered_workers_++ == 0) {
    absl::StatusOr<uint8_t> claimed = claimGeneration(generation_);
    RETURN_IF_NOT_OK_REF(claimed.status());
    generation_ = *claimed;
  }
  return publish_on_register_ && registered_workers_ == concurrency_ ? publishGeneration()
                                                                     : absl::OkStatus();
}

QuicConnectionIdGeneratorPtr Factory::createQuicConnectionIdGenerator(uint32_t worker_index) {
  // Published by the first worker, the others wait for it.
  if (!publish_on_register_ && !isInert()) {
    absl::call_once(publish_once_, [this] {
      const absl::Status status = publishGeneration();
      // Fails only without memory or file descriptors, or with pins changed by hand.
      RELEASE_ASSERT(status.ok(), fmt::format("listener_generation: publishing generation {}: {}",
                                              generation_, status.message()));
    });
  }
  return std::make_unique<ListenerGenerationConnectionIdGenerator>(random_, key_, generation_,
                                                                   worker_index);
}

QuicConnectionIdWorkerSelector Factory::getCompatibleConnectionIdWorkerSelector(uint32_t) {
  return [](const Buffer::Instance&, uint32_t default_value) { return default_value; };
}

} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
