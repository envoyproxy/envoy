#include "source/extensions/quic/connection_id_generator/quic_lb/quic_lb.h"

#include <cstddef>
#include <span>

#include "envoy/server/transport_socket_config.h"

#include "source/common/common/base64.h"
#include "source/common/config/datasource.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/quic/envoy_quic_utils.h"

#include "quiche/quic/load_balancer/load_balancer_encoder.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace QuicLb {

QuicLbConnectionIdGenerator::QuicLbConnectionIdGenerator(
    ThreadLocal::TypedSlot<ThreadLocalData>& tls, uint32_t worker_id)
    : tls_slot_(tls), worker_id_(worker_id) {
  ASSERT(worker_id <= UINT8_MAX,
         "worker id constraint should have been validated in Factory::create");
}

std::optional<quic::QuicConnectionId>
QuicLbConnectionIdGenerator::GenerateNextConnectionId(const quic::QuicConnectionId&) {
  // Encoder doesn't allow generating connection IDs when not using encryption to prevent making
  // a new linkable connection ID.
  //
  // This code is unsafe right now and for testing; override that by calling
  // GenerateConnectionId().
  auto new_cid = tls_slot_->encoder_.GenerateConnectionId();
  return appendRoutingId(new_cid);
}

std::optional<quic::QuicConnectionId>
QuicLbConnectionIdGenerator::MaybeReplaceConnectionId(const quic::QuicConnectionId& original,
                                                      const quic::ParsedQuicVersion& version) {
  auto new_cid = tls_slot_->encoder_.MaybeReplaceConnectionId(original, version);
  if (new_cid.has_value()) {
    return appendRoutingId(new_cid.value());
  }

  return std::nullopt;
}

uint8_t QuicLbConnectionIdGenerator::ConnectionIdLength(uint8_t first_byte) const {
  return tls_slot_->encoder_.ConnectionIdLength(first_byte) + sizeof(WorkerRoutingIdValue);
}

std::optional<quic::QuicConnectionId>
QuicLbConnectionIdGenerator::appendRoutingId(quic::QuicConnectionId& new_connection_id) {
  // TODO(ggreenway): the thread ID should be encoded and protected in such a way that the value
  // does not require decrypting the CID, but that a passive observer can not easily link
  // thread IDs for different CIDs on the same connection. See
  // https://datatracker.ietf.org/doc/html/draft-ietf-quic-load-balancers#name-server-process-demultiplexi.

  uint8_t buffer[quic::kQuicMaxConnectionIdWithLengthPrefixLength];

  const uint16_t new_length = new_connection_id.length() + sizeof(WorkerRoutingIdValue);
  if (new_length > sizeof(buffer)) {
    IS_ENVOY_BUG("Connection id long");
    return {};
  }

  memcpy(buffer, new_connection_id.data(), new_connection_id.length()); // NOLINT(safe-memcpy)

  WorkerRoutingIdValue* routing_info_destination =
      reinterpret_cast<WorkerRoutingIdValue*>(buffer + new_connection_id.length());

  static_assert(
      sizeof(*routing_info_destination) == sizeof(uint8_t),
      "Below line needs memcpy due to possibly unaligned data if the size is not a single byte");

  // Stamp the id as the trailing byte. This adds a small amount of linkability.
  *routing_info_destination = worker_id_;

  ENVOY_LOG_MISC(trace, "generating new connection id for worker_id {}, len {} {}", worker_id_,
                 new_length,
                 quic::QuicConnectionId(absl::Span<const uint8_t>(buffer, new_length)).ToString());

  return quic::QuicConnectionId(absl::Span<const uint8_t>(buffer, new_length));
}

QuicLbConnectionIdGenerator::ThreadLocalData::ThreadLocalData(
    const envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config& config,
    absl::string_view server_id)
    : encoder_(*quic::QuicRandom::GetInstance(), nullptr /* visitor */,
               true /* len_self_encoded */),
      unencrypted_mode_(config.unencrypted_mode()),
      nonce_length_bytes_(config.nonce_length_bytes()), server_id_(server_id) {}

absl::StatusOr<std::shared_ptr<QuicLbConnectionIdGenerator::ThreadLocalData>>
QuicLbConnectionIdGenerator::ThreadLocalData::create(
    const envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config& config,
    const absl::string_view server_id) {

  std::shared_ptr<QuicLbConnectionIdGenerator::ThreadLocalData> ret(
      new QuicLbConnectionIdGenerator::ThreadLocalData(config, server_id));

  return ret;
}

absl::Status
QuicLbConnectionIdGenerator::ThreadLocalData::updateKeyAndVersion(absl::string_view key,
                                                                  uint8_t version) {
  std::optional<quic::LoadBalancerConfig> lb_config;
  if (unencrypted_mode_) {
    lb_config = quic::LoadBalancerConfig::CreateUnencrypted(version, server_id_.length(),
                                                            nonce_length_bytes_);
  } else {
    lb_config =
        quic::LoadBalancerConfig::Create(version, server_id_.length(), nonce_length_bytes_, key);
  }

  if (!lb_config.has_value()) {
    return absl::InvalidArgumentError("error generating quic::LoadBalancerConfig");
  }
  if (version_ == version) {
    // The encoder refuses a config with the active config ID, so the active one is deleted first.
    // Nothing runs on this thread in between, so no connection ID is generated without a config.
    encoder_.DeleteConfig();
    version_.reset();
  }
  bool success = encoder_.UpdateConfig(lb_config.value(), server_id_);
  if (!success) {
    return absl::InvalidArgumentError("Error setting configuration of quic-lb CID encoder");
  }
  version_ = version;

  return absl::OkStatus();
}

namespace {

Secret::GenericSecretConfigProviderSharedPtr
secretsProvider(const envoy::extensions::transport_sockets::tls::v3::SdsSecretConfig& config,
                Server::Configuration::ServerFactoryContext& server_context,
                Init::Manager& init_manager) {
  if (config.has_sds_config()) {
    return server_context.secretManager().findOrCreateGenericSecretProvider(
        config.sds_config(), config.name(), server_context, init_manager, true);
  } else {
    return server_context.secretManager().findStaticGenericSecretProvider(config.name());
  }
}

} // namespace

absl::StatusOr<Factory::KeyAndVersion> Factory::getAndValidateKeyAndVersion(
    const envoy::extensions::transport_sockets::tls::v3::GenericSecret& secret, Api::Api& api) {
  const auto& secrets = secret.secrets();

  auto key_it = secrets.find("encryption_key");
  if (key_it == secrets.end()) {
    return absl::InvalidArgumentError("Missing 'encryption_key'");
  }

  auto key_or_result = Config::DataSource::read(key_it->second, false, api);
  RETURN_IF_NOT_OK_REF(key_or_result.status());

  const std::string key = key_or_result.value();
  if (key.size() != quic::kLoadBalancerKeyLen) {
    return absl::InvalidArgumentError(
        fmt::format("'encryption_key' length was {}, but it must be length {}", key.size(),
                    quic::kLoadBalancerKeyLen));
  }

  auto version_it = secrets.find("configuration_version");
  if (version_it == secrets.end()) {
    return absl::InvalidArgumentError("Missing 'configuration_version'");
  }

  auto version_or_result = Config::DataSource::read(version_it->second, false, api);
  RETURN_IF_NOT_OK_REF(version_or_result.status());

  if (version_or_result.value().size() != sizeof(uint8_t)) {
    return absl::InvalidArgumentError(
        fmt::format("'configuration_version' length was {}, but it must be length 1 byte",
                    version_or_result.value().size()));
  }
  const uint8_t version = version_or_result.value().data()[0];
  if (version >= quic::kNumLoadBalancerConfigs) {
    return absl::InvalidArgumentError(
        fmt::format("'configuration_version' was {}, but must be less than {}", version,
                    quic::kNumLoadBalancerConfigs));
  }

  return KeyAndVersion{std::move(key), version};
}

Factory::Factory(
    const envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config& config)
    : config_(config) {}

absl::StatusOr<std::unique_ptr<Factory>>
Factory::create(const envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config& config,
                Server::Configuration::FactoryContext& context) {
  // The worker ID is stored in a single byte in the connection ID, so restrict use to concurrency
  // values compatible with this scheme.
  // TODO(ggreenway): use additional bytes for higher concurrency.
  if (context.serverFactoryContext().options().concurrency() >= UINT8_MAX) {
    return absl::InvalidArgumentError("envoy.quic.connection_id_generator.quic_lb cannot be used "
                                      "with a concurrency greater than 256");
  }

  std::unique_ptr<Factory> ret(new Factory(config));

  auto server_id_or_result =
      Config::DataSource::read(config.server_id(), false, context.serverFactoryContext().api());
  RETURN_IF_NOT_OK_REF(server_id_or_result.status());

  std::string server_id = server_id_or_result.value();

  if (config.server_id_base64_encoded()) {
    server_id = Base64::decodeWithoutPadding(server_id);
  }

  if (config.expected_server_id_length() > 0 &&
      config.expected_server_id_length() != server_id.size()) {
    return absl::InvalidArgumentError(
        fmt::format("'expected_server_id_length' {} does not match actual 'server_id' length {}",
                    config.expected_server_id_length(), server_id.size()));
  }

  constexpr auto cid_length_and_version_prefix = sizeof(uint8_t);
  constexpr auto fixed_components_len =
      cid_length_and_version_prefix + sizeof(WorkerRoutingIdValue);
  if ((server_id.size() + config.nonce_length_bytes() + fixed_components_len) >
      quic::kQuicMaxConnectionIdWithLengthPrefixLength) {
    static_assert(quic::kQuicMaxConnectionIdWithLengthPrefixLength - fixed_components_len == 18);
    return absl::InvalidArgumentError(fmt::format(
        "'server_id' length ({}) and 'nonce_length_bytes' ({}) combined must be 18 bytes or less.",
        server_id.size(), config.nonce_length_bytes()));
  }

  // Create a test instance using all the same parameters, but with a fake key (because we don't
  // have the real key yet) to surface any errors while we're still in the config loading stage.
  {
    auto test_instance_or_result =
        QuicLbConnectionIdGenerator::ThreadLocalData::create(config, server_id);
    RETURN_IF_NOT_OK_REF(test_instance_or_result.status());
    std::string test_key(quic::kLoadBalancerKeyLen, '0');
    auto result = test_instance_or_result.value()->updateKeyAndVersion(test_key, 0);
    RETURN_IF_NOT_OK_REF(result);
  }

  ENVOY_LOG_MISC(debug, "Configuring quic-lb with server_id length {} and nonce length {}",
                 server_id.length(), config.nonce_length_bytes());

  ret->tls_slot_ = ThreadLocal::TypedSlot<QuicLbConnectionIdGenerator::ThreadLocalData>::makeUnique(
      context.serverFactoryContext().threadLocal());

  // using InitializeCb = std::function<std::shared_ptr<T>(Event::Dispatcher & dispatcher)>;
  ret->tls_slot_->set(
      [=](Event::Dispatcher&) -> std::shared_ptr<QuicLbConnectionIdGenerator::ThreadLocalData> {
        auto result = QuicLbConnectionIdGenerator::ThreadLocalData::create(config, server_id);
        ASSERT(result.status().ok()); // Configuration was validated above.
        return result.value();
      });

  ret->secrets_provider_ = secretsProvider(config.encryption_parameters(),
                                           context.serverFactoryContext(), context.initManager());
  if (ret->secrets_provider_ == nullptr) {
    return absl::InvalidArgumentError("invalid encryption_parameters config");
  }

  ret->secrets_provider_validation_callback_handle_ = ret->secrets_provider_->addValidationCallback(
      [&api = context.serverFactoryContext().api()](
          const envoy::extensions::transport_sockets::tls::v3::GenericSecret& secret)
          -> absl::Status { return getAndValidateKeyAndVersion(secret, api).status(); });

  ret->secrets_provider_update_callback_handle_ = ret->secrets_provider_->addUpdateCallback(
      [&factory = *ret, &api = context.serverFactoryContext().api()]() -> absl::Status {
        return factory.updateSecret(api);
      });

  if (ret->secrets_provider_->secret()) {
    auto status = ret->updateSecret(context.serverFactoryContext().api());
    RETURN_IF_NOT_OK_REF(status);
  }

  return ret;
}

absl::Status Factory::updateSecret(Api::Api& api) {
  const envoy::extensions::transport_sockets::tls::v3::GenericSecret* secret =
      secrets_provider_->secret();
  if (secret == nullptr) {
    return absl::NotFoundError("secret update callback called with empty secret");
  }

  auto data_or_result = getAndValidateKeyAndVersion(*secret, api);

  RETURN_IF_NOT_OK_REF(data_or_result.status());

  if (key_and_version_.has_value() &&
      key_and_version_->configuration_version_ == data_or_result->configuration_version_) {
    // The key is not used in unencrypted mode, so only the version can change the configuration.
    if (config_.unencrypted_mode() ||
        key_and_version_->encryption_key_ == data_or_result->encryption_key_) {
      return absl::OkStatus();
    }
    ENVOY_LOG_MISC(warn,
                   "quic-lb: 'encryption_key' changed without changing 'configuration_version' "
                   "{}; connection IDs issued under the previous key may no longer be routed to "
                   "this server by a load balancer",
                   data_or_result->configuration_version_);
  }
  key_and_version_ = data_or_result.value();

  tls_slot_->runOnAllThreads(
      [data = data_or_result.value()](OptRef<QuicLbConnectionIdGenerator::ThreadLocalData> obj) {
        ASSERT(obj.has_value(), "Guaranteed if `set()` was previously called on the tls slot");

        auto result = obj->updateKeyAndVersion(data.encryption_key_, data.configuration_version_);

        // Because all parameters were validated earlier, it should not be possible for this
        // to fail.
        ENVOY_BUG(result.ok(), "quic_lb unexpected error in updating configuration; old "
                               "configuration will still be used");
      });

  return absl::OkStatus();
}

QuicConnectionIdGeneratorPtr Factory::createQuicConnectionIdGenerator(uint32_t worker_id) {
  return std::make_unique<QuicLbConnectionIdGenerator>(*tls_slot_, worker_id);
}

absl::StatusOr<Network::Socket::OptionConstSharedPtr>
Factory::createCompatibleLinuxBpfSocketOption(uint32_t concurrency) {
#if defined(SO_ATTACH_REUSEPORT_CBPF) && defined(__linux__)
  filter_ = {
      // This was generated by running `./compile_bpf.sh` in this directory, using route.bpf.
      {0x80, 0, 0, 0000000000},  {0x07, 0, 0, 0000000000},   {0x35, 0, 21, 0x00000009},
      {0x30, 0, 0, 0000000000},  {0x54, 0, 0, 0x00000080},   {0x15, 0, 9, 0000000000},
      {0x30, 0, 0, 0x00000001},  {0x54, 0, 0, 0x0000001f},   {0x04, 0, 0, 0x00000003},
      {0x2d, 14, 0, 0000000000}, {0x14, 0, 0, 0x00000001},   {0x07, 0, 0, 0000000000},
      {0x50, 0, 0, 0000000000},  {0x35, 10, 0, concurrency}, {0x16, 0, 0, 0000000000},
      {0x80, 0, 0, 0000000000},  {0x35, 0, 7, 0x0000000e},   {0x30, 0, 0, 0x00000005},
      {0x04, 0, 0, 0x00000006},  {0x2d, 4, 0, 0000000000},   {0x14, 0, 0, 0x00000001},
      {0x07, 0, 0, 0000000000},  {0x50, 0, 0, 0000000000},   {0x05, 0, 0, 0x00000001},
      {0x20, 0, 0, 0xfffff020},  {0x94, 0, 0, concurrency},  {0x16, 0, 0, 0000000000},
  };

  // Note that this option refers to the BPF program data above, which must live until the
  // option is used. The program is kept as a member variable for this purpose.
  prog_.len = filter_.size();
  prog_.filter = filter_.data();
  return std::make_shared<Network::SocketOptionImpl>(
      envoy::config::core::v3::SocketOption::STATE_BOUND, ENVOY_ATTACH_REUSEPORT_CBPF,
      absl::string_view(reinterpret_cast<char*>(&prog_), sizeof(prog_)));
#else
  UNREFERENCED_PARAMETER(concurrency);
  return absl::UnimplementedError(
      "envoy.quic.connection_id_generator.quic_lb is not implemented on this platform");
#endif
}

static uint32_t bpfEquivalentFunction(const Buffer::Instance& packet, uint8_t concurrency,
                                      uint32_t default_value) {
  const uint64_t packet_length = packet.length();
  if (packet_length < 9) {
    ENVOY_LOG_MISC(trace, "packet length < 9: {}", packet_length);
    return default_value;
  }

  uint8_t first_octet;
  packet.copyOut(0, std::as_writable_bytes(std::span(&first_octet, 1)));

  if (first_octet & 0x80) {
    // IETF QUIC long header.
    // The connection id length is the 6th byte.
    // The connection id starts from 7th byte.
    // Minimum length of a long header packet is 14.
    constexpr size_t kCIDLenOffset = 5;
    constexpr size_t kCIDOffset = 6;

    if (packet_length < 14) {
      ENVOY_LOG_MISC(trace, "long header packet length less than 14: {}", packet_length);
      return default_value;
    }

    uint8_t connection_id_snippet;

    uint8_t id_len;
    packet.copyOut(kCIDLenOffset, std::as_writable_bytes(std::span(&id_len, 1)));

    if (packet_length < (kCIDOffset + id_len)) {
      ENVOY_LOG_MISC(trace, "long header packet {} length less than CID length {}", packet_length,
                     id_len);
      return default_value;
    }

    packet.copyOut(kCIDOffset + id_len - sizeof(connection_id_snippet),
                   std::as_writable_bytes(std::span(&connection_id_snippet, 1)));
    ENVOY_LOG_MISC(trace, "long header for worker {}", connection_id_snippet % concurrency);
    return connection_id_snippet % concurrency;
  } else {
    // IETF QUIC short header.
    // The connection id starts from 2nd byte.
    // All short headers will have a CID generated by quic-lb.
    constexpr size_t kCIDOffset = 1;

    uint8_t config_version_and_length;
    packet.copyOut(kCIDOffset, std::as_writable_bytes(std::span(&config_version_and_length, 1)));

    // This length does not include the initial length byte or the trailing worker-id bytes.
    const uint8_t encrypted_cid_length = config_version_and_length & quic::kLoadBalancerLengthMask;

    const uint8_t worker_id_offset =
        kCIDOffset + sizeof(encrypted_cid_length) + encrypted_cid_length;

    WorkerRoutingIdValue worker_id;
    if (packet_length < (worker_id_offset + sizeof(worker_id))) {
      ENVOY_LOG_MISC(trace, "short header packet length {} shorter than encoded length {}",
                     packet_length, encrypted_cid_length);
      return default_value;
    }

    packet.copyOut(worker_id_offset, std::as_writable_bytes(std::span(&worker_id, 1)));
    if (worker_id >= concurrency) {
      ENVOY_LOG_MISC(trace, "short header unexpected value {} >= {}", worker_id, concurrency);
      return default_value;
    }

    ENVOY_LOG_MISC(trace, "short header for worker {}", worker_id);
    return worker_id;
  }
}

QuicConnectionIdWorkerSelector
Factory::getCompatibleConnectionIdWorkerSelector(uint32_t concurrency) {
  return [concurrency](const Buffer::Instance& packet, uint32_t default_value) {
    return bpfEquivalentFunction(packet, concurrency, default_value);
  };
}

} // namespace QuicLb
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
