#include "source/common/network/socket_option_factory.h"
#include "source/extensions/quic/connection_id_generator/quic_lb/quic_lb.h"

#include "test/mocks/secret/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/status_utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "quiche/quic/load_balancer/load_balancer_config.h"
#include "quiche/quic/platform/api/quic_test.h"
#include "quiche/quic/test_tools/quic_test_utils.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace QuicLb {

namespace {

const absl::string_view kSecretName = "test";

std::unique_ptr<QuicLbConnectionIdGenerator> createTypedIdGenerator(Factory& factory,
                                                                    uint32_t worker_index = 0) {
  QuicConnectionIdGeneratorPtr generator = factory.createQuicConnectionIdGenerator(worker_index);
  return std::unique_ptr<QuicLbConnectionIdGenerator>(
      static_cast<QuicLbConnectionIdGenerator*>(generator.release()));
}

envoy::extensions::transport_sockets::tls::v3::Secret
encryptionParamaters(uint8_t version_int = 0, std::string key_str = "0123456789abcdef") {
  envoy::extensions::transport_sockets::tls::v3::Secret encryption_parameters;
  encryption_parameters.set_name(kSecretName);
  auto& secrets = *encryption_parameters.mutable_generic_secret()->mutable_secrets();
  envoy::config::core::v3::DataSource key;
  key.set_inline_string(key_str);
  secrets["encryption_key"] = key;
  envoy::config::core::v3::DataSource version;
  std::string version_bytes;
  version_bytes.resize(1);
  version_bytes.data()[0] = version_int;
  version.set_inline_bytes(version_bytes);
  secrets["configuration_version"] = version;

  return encryption_parameters;
}

// Creates a set of sockets in a reuse-port group and attaches the BPF filter from
// the provided connection id generator.
//
// With this setup, specific UDP payloads for testing QUIC header processing can
// be tested, and the socket which receives the packet is determined to validate
// correct functionality of the BPF program.
class KernelBpfTester {
public:
  static absl::StatusOr<KernelBpfTester> create(uint32_t concurrency,
                                                EnvoyQuicConnectionIdGeneratorFactory& factory) {
    auto opt_or_error = factory.createCompatibleLinuxBpfSocketOption(concurrency);
    RETURN_IF_NOT_OK_REF(opt_or_error.status());
    return KernelBpfTester(concurrency, std::move(opt_or_error.value()));
  }

  KernelBpfTester(uint32_t concurrency, Network::Socket::OptionConstSharedPtr option) {
    sockets_.resize(1);

    // Create the first socket on an unused address.
    std::tie(address_, sockets_[0]) = Network::Test::bindFreeLoopbackPort(
        Network::Address::IpVersion::v4, Network::Socket::Type::Datagram, true);
    sockets_[0]->addOption(option);
    Network::Socket::applyOptions(sockets_[0]->options(), *sockets_[0],
                                  envoy::config::core::v3::SocketOption::STATE_BOUND);

    // Create the rest of the sockets on the same address as the first.
    for (uint32_t i = 0; i < concurrency - 1; i++) {
      Network::SocketPtr sock = std::make_unique<Network::SocketImpl>(
          Network::Socket::Type::Datagram, address_, nullptr, Network::SocketCreationOptions{});
      sock->addOptions(Network::SocketOptionFactory::buildReusePortOptions());
      Network::Socket::applyOptions(sock->options(), *sock,
                                    envoy::config::core::v3::SocketOption::STATE_PREBIND);
      Api::SysCallIntResult result = sock->bind(address_);
      EXPECT_EQ(0, result.return_value_);
      sockets_.emplace_back(std::move(sock));
    }

    // Create a client socket for sending raw packets to the group of server sockets.
    std::tie(client_address_, client_) = Network::Test::bindFreeLoopbackPort(
        Network::Address::IpVersion::v4, Network::Socket::Type::Datagram, false);

    const std::string test_data("abcd"); // This is shorter than the minimum QUIC header length.
    Buffer::OwnedImpl test_msg(test_data);

    default_host_ = sendAndGetRecipient(test_msg);
    non_default_host_ = (default_host_ + 1) % concurrency;
    ASSERT(default_host_ != non_default_host_);
  }

  // Send `data` to the socket group and return which socket index received it.
  uint32_t sendAndGetRecipient(const Buffer::OwnedImpl& data) {
    Buffer::OwnedImpl buffer;
    uint32_t recipient = UINT32_MAX;
    auto result = client_->ioHandle().sendmsg(data.getRawSlices().data(),
                                              data.getRawSlices().size(), 0, nullptr, *address_);
    EXPECT_TRUE(result.ok());

    // Retry reading the packet until it is delivered or there is a timeout.
    for (uint32_t iterations = 0; iterations < 1000 && recipient == UINT32_MAX; iterations++) {
      for (uint32_t i = 0; i < sockets_.size(); i++) {
        Buffer::OwnedImpl recv_buf;
        auto reservation = recv_buf.reserveSingleSlice(128);
        auto slice = reservation.slice();
        Network::IoHandle::RecvMsgOutput output(1, nullptr);
        result =
            sockets_[i]->ioHandle().recvmsg(&slice, 1, client_address_->ip()->port(), {}, output);
        if (!result.wouldBlock()) {
          EXPECT_TRUE(result.ok());
          reservation.commit(result.return_value_);
          if (recv_buf.toString() == data.toString()) {
            recipient = i;
            break;
          }
        }
      }
      absl::SleepFor(absl::Milliseconds(1));
    }
    EXPECT_NE(recipient, UINT32_MAX);

    return recipient;
  }

  // The host that the client is directed to if there isn't a valid QUIC header.
  uint32_t defaultHost() const {
    ASSERT(default_host_ != UINT32_MAX);
    return default_host_;
  }

  // A host that is a valid index and is not the `defaultHost()`.
  uint32_t nonDefaultHost() const {
    ASSERT(non_default_host_ != UINT32_MAX);
    return non_default_host_;
  }

private:
  Network::Address::InstanceConstSharedPtr address_;
  std::vector<Network::SocketPtr> sockets_;
  Network::Address::InstanceConstSharedPtr client_address_;
  Network::SocketPtr client_;
  uint32_t default_host_{UINT32_MAX};
  uint32_t non_default_host_{UINT32_MAX};
};

} // namespace

TEST(QuicLbTest, InvalidConfig) {
  uint8_t id_data[] = {0xab, 0xcd, 0xef, 0x12, 0x34, 0x56};
  envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config cfg;
  cfg.mutable_server_id()->set_inline_bytes(id_data, sizeof(id_data));
  cfg.set_nonce_length_bytes(10);

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;

  // Missing static secret.
  cfg.mutable_encryption_parameters()->set_name(kSecretName);
  absl::StatusOr<std::unique_ptr<Factory>> factory_or_status =
      Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(), "invalid encryption_parameters config");

  // Missing encryption key.
  envoy::extensions::transport_sockets::tls::v3::Secret encryption_parameters;
  encryption_parameters.set_name(kSecretName);
  encryption_parameters.mutable_generic_secret();
  auto status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryption_parameters);
  EXPECT_OK(status);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(), "Missing 'encryption_key'");

  // Invalid key length.
  auto& secrets = *encryption_parameters.mutable_generic_secret()->mutable_secrets();
  envoy::config::core::v3::DataSource key;
  key.set_inline_string("bad");
  secrets["encryption_key"] = key;
  factory_context.server_factory_context_.resetSecretManager();
  status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryption_parameters);
  EXPECT_OK(status);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(),
            "'encryption_key' length was 3, but it must be length 16");

  // Missing version.
  key.set_inline_string("0123456789abcdef");
  secrets["encryption_key"] = key;
  factory_context.server_factory_context_.resetSecretManager();
  status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryption_parameters);
  EXPECT_OK(status);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(), "Missing 'configuration_version'");

  // Bad version length.
  envoy::config::core::v3::DataSource version;
  std::string version_bytes;
  version_bytes.resize(2);
  version.set_inline_bytes(version_bytes);
  secrets["configuration_version"] = version;
  factory_context.server_factory_context_.resetSecretManager();
  status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryption_parameters);
  EXPECT_OK(status);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(),
            "'configuration_version' length was 2, but it must be length 1 byte");

  // Bad version value.
  version_bytes.resize(1);
  version_bytes.data()[0] = 7;
  version.set_inline_bytes(version_bytes);
  secrets["configuration_version"] = version;
  factory_context.server_factory_context_.resetSecretManager();
  status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryption_parameters);
  EXPECT_OK(status);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(),
            "'configuration_version' was 7, but must be less than 7");

  // Valid config.
  version_bytes.data()[0] = 6;
  version.set_inline_bytes(version_bytes);
  secrets["configuration_version"] = version;
  factory_context.server_factory_context_.resetSecretManager();
  status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryption_parameters);
  EXPECT_OK(status);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_OK(factory_or_status);

  // Server ID length mismatch
  cfg.set_expected_server_id_length(3);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(),
            "'expected_server_id_length' 3 does not match actual 'server_id' length 6");

  // Valid config with expected length set.
  cfg.set_expected_server_id_length(6);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_OK(factory_or_status);

  // Invalid concurrency.
  EXPECT_CALL(factory_context.server_factory_context_.options_, concurrency())
      .WillOnce(testing::Return(257))
      .WillRepeatedly(testing::Return(8)); // To make subsequent tests pass.
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(factory_or_status.status().message(),
            "envoy.quic.connection_id_generator.quic_lb cannot be used "
            "with a concurrency greater than 256");

  // Invalid combined length.
  cfg.set_nonce_length_bytes(12);
  cfg.mutable_server_id()->set_inline_string("1234567");
  cfg.set_expected_server_id_length(0);
  factory_or_status = Factory::create(cfg, factory_context);
  EXPECT_EQ(
      factory_or_status.status().message(),
      "'server_id' length (7) and 'nonce_length_bytes' (12) combined must be 18 bytes or less.");
}

// Validate that the server ID is present in plaintext when `unencrypted_mode`
// is enabled.
TEST(QuicLbTest, Unencrypted) {
  uint8_t id_data[] = {0xab, 0xcd, 0xef, 0x12, 0x34, 0x56};
  envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config cfg;
  cfg.set_unencrypted_mode(true);
  cfg.mutable_server_id()->set_inline_bytes(id_data, sizeof(id_data));
  cfg.set_nonce_length_bytes(10);
  cfg.mutable_encryption_parameters()->set_name(kSecretName);

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;

  auto status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryptionParamaters(0));
  absl::StatusOr<std::unique_ptr<Factory>> factory_or_status =
      Factory::create(cfg, factory_context);
  auto generator = createTypedIdGenerator(*factory_or_status.value());
  auto new_cid = generator->GenerateNextConnectionId(quic::QuicConnectionId{});
  EXPECT_TRUE(new_cid.has_value());
  uint8_t expected[1 + sizeof(id_data)];
  expected[0] = 16; // Configured length of encoded portion of CID. Zero version means the high bits
                    // are all unset.
  memcpy(expected + 1, id_data, sizeof(id_data));
  ASSERT_GT(new_cid->length(), sizeof(expected));

  // First bytes should be the version followed by unencrypted server ID.
  EXPECT_EQ(absl::Span(reinterpret_cast<const uint8_t*>(new_cid->data()), sizeof(expected)),
            absl::Span(expected, sizeof(expected)));
}

TEST(QuicLbTest, Base64ServerId) {
  constexpr absl::string_view id_data_base64 = "dGVzdHRlc3Q=";
  constexpr absl::string_view id_data = "testtest";

  envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config cfg;
  cfg.set_unencrypted_mode(true);
  cfg.mutable_server_id()->set_inline_string(id_data_base64);
  cfg.set_server_id_base64_encoded(true);
  cfg.set_expected_server_id_length(id_data.length());
  cfg.set_nonce_length_bytes(8);
  cfg.mutable_encryption_parameters()->set_name(kSecretName);

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;

  auto status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryptionParamaters(0));
  absl::StatusOr<std::unique_ptr<Factory>> factory_or_status =
      Factory::create(cfg, factory_context);
  auto generator = createTypedIdGenerator(*factory_or_status.value());
  auto new_cid = generator->GenerateNextConnectionId(quic::QuicConnectionId{});
  EXPECT_TRUE(new_cid.has_value());
  uint8_t expected[1 + id_data.size()];
  expected[0] = 16; // Configured length of encoded portion of CID. Zero version means the high bits
                    // are all unset.
  memcpy(expected + 1, id_data.data(), id_data.size());
  ASSERT_GT(new_cid->length(), sizeof(expected));

  // First bytes should be the version followed by unencrypted server ID.
  EXPECT_EQ(absl::Span(reinterpret_cast<const uint8_t*>(new_cid->data()), sizeof(expected)),
            absl::Span(expected, sizeof(expected)));
}

TEST(QuicLbTest, TooLong) {
  uint8_t id_data[] = {0xab, 0xcd, 0xef, 0x12, 0x34, 0x56};
  envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config cfg;
  cfg.mutable_server_id()->set_inline_bytes(id_data, sizeof(id_data));
  cfg.set_nonce_length_bytes(10);
  cfg.mutable_encryption_parameters()->set_name(kSecretName);

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;

  auto status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryptionParamaters(0));
  absl::StatusOr<std::unique_ptr<Factory>> factory_or_status =
      Factory::create(cfg, factory_context);
  auto generator = createTypedIdGenerator(*factory_or_status.value());
  quic::QuicConnectionId id;
  id.set_length(21);
  EXPECT_ENVOY_BUG(generator->appendRoutingId(id), "Connection id long");
}

TEST(QuicLbTest, WorkerSelector) {
  uint8_t id_data[] = {0xab, 0xcd, 0xef, 0x12, 0x34, 0x56};
  envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config cfg;
  cfg.mutable_server_id()->set_inline_bytes(id_data, sizeof(id_data));
  cfg.set_nonce_length_bytes(10);
  cfg.mutable_encryption_parameters()->set_name(kSecretName);

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;

  auto status = factory_context.server_factory_context_.secretManager().addStaticSecret(
      encryptionParamaters(0));
  absl::StatusOr<std::unique_ptr<Factory>> factory_or_status =
      Factory::create(cfg, factory_context);
  ASSERT_OK(factory_or_status.status());
  constexpr uint32_t concurrency = 8;
  QuicConnectionIdWorkerSelector selector =
      factory_or_status.value()->getCompatibleConnectionIdWorkerSelector(concurrency);

  auto bpf_tester = KernelBpfTester::create(concurrency, *factory_or_status.value());
  if (absl::IsUnimplemented(bpf_tester.status())) {
    ENVOY_LOG_MISC(error, "Cannot test BPF filter on this OS/kernel");
  } else {
    ASSERT_OK(bpf_tester);
  }
  const uint32_t default_host = bpf_tester.ok() ? bpf_tester->defaultHost() : UINT32_MAX / 2;
  const uint32_t non_default_host =
      bpf_tester.ok() ? bpf_tester->nonDefaultHost() : (default_host + 1) % concurrency;

  Buffer::OwnedImpl buffer;

  // Define a macro so that failure line numbers are useful.
#define BPF_EXPECT_EQ(a, b)                                                                        \
  if (bpf_tester.ok()) {                                                                           \
    EXPECT_EQ(a, b);                                                                               \
  }

  // Packet too short.
  buffer.add(std::string(8, 0));
  EXPECT_EQ(default_host, selector(buffer, default_host));
  BPF_EXPECT_EQ(default_host, bpf_tester->sendAndGetRecipient(buffer));

  // Long header too short.
  buffer = Buffer::OwnedImpl();
  buffer.add(std::string(13, 0));
  uint8_t* buf = reinterpret_cast<uint8_t*>(buffer.linearize(buffer.length()));
  buf[0] = 0x80; // Long header
  buf[5] = 20;   // `DCID` length
  EXPECT_EQ(default_host, selector(buffer, default_host));
  BPF_EXPECT_EQ(default_host, bpf_tester->sendAndGetRecipient(buffer));

  // Long header: packet shorter than encoded CID length.
  buffer.add(std::string(5, 0));
  EXPECT_EQ(default_host, selector(buffer, default_host));
  BPF_EXPECT_EQ(default_host, bpf_tester->sendAndGetRecipient(buffer));

  // Long header: success.
  buffer = Buffer::OwnedImpl();
  buffer.add(std::string(32, 0));
  buf = reinterpret_cast<uint8_t*>(buffer.linearize(buffer.length()));
  buf[0] = 0x80; // Long header
  buf[5] = 8;    // `DCID` length
  buf[5 + 8] = (4 * concurrency) + non_default_host;
  EXPECT_EQ(non_default_host, selector(buffer, default_host));
  BPF_EXPECT_EQ(non_default_host, bpf_tester->sendAndGetRecipient(buffer));

  // Short header: too short.
  buffer = Buffer::OwnedImpl();
  buffer.add(std::string(12, 0));
  buf = reinterpret_cast<uint8_t*>(buffer.linearize(buffer.length()));
  buf[0] = 0x00; // Short header
  buf[1] = 12;   // Encoded length.
  EXPECT_EQ(default_host, selector(buffer, default_host));
  BPF_EXPECT_EQ(default_host, bpf_tester->sendAndGetRecipient(buffer));

  // Short header: invalid concurrency.
  buffer = Buffer::OwnedImpl();
  buffer.add(std::string(12, 0));
  buf = reinterpret_cast<uint8_t*>(buffer.linearize(buffer.length()));
  buf[0] = 0x00;                // Short header
  buf[1] = 8;                   // Encoded length.
  buf[1 + 8 + 1] = concurrency; // Worker ID suffix.
  EXPECT_EQ(default_host, selector(buffer, default_host));
  BPF_EXPECT_EQ(default_host, bpf_tester->sendAndGetRecipient(buffer));

  // Short header: valid.
  buffer = Buffer::OwnedImpl();
  buffer.add(std::string(12, 0));
  buf = reinterpret_cast<uint8_t*>(buffer.linearize(buffer.length()));
  buf[0] = 0x00;                     // Short header
  buf[1] = 8;                        // Encoded length.
  buf[1 + 8 + 1] = non_default_host; // Worker ID suffix.
  EXPECT_EQ(non_default_host, selector(buffer, default_host));
  BPF_EXPECT_EQ(non_default_host, bpf_tester->sendAndGetRecipient(buffer));
}

class QuicLbSecretUpdateTest : public testing::TestWithParam<bool> {
public:
  void initialize(bool has_secret) {
    has_secret_ = has_secret;
    secret_ = encryptionParamaters().generic_secret();
    auto manager = std::make_unique<testing::StrictMock<Secret::MockSecretManager>>();
    auto& manager_ref = *manager;
    factory_context_.server_factory_context_.secret_manager_ = std::move(manager);
    EXPECT_CALL(manager_ref, findOrCreateGenericSecretProvider(_, _, _, _, _))
        .WillOnce(testing::Return(secret_provider_));
    EXPECT_CALL(*secret_provider_, addValidationCallback(_))
        .WillOnce([this](std::function<absl::Status(const SecretType&)> callback) {
          validation_callback_ = std::move(callback);
          return nullptr;
        });
    EXPECT_CALL(*secret_provider_, addUpdateCallback(_))
        .WillOnce([this](std::function<absl::Status()> callback) {
          update_callback_ = std::move(callback);
          return nullptr;
        });
    EXPECT_CALL(*secret_provider_, secret()).WillRepeatedly([this]() -> SecretType* {
      return has_secret_ ? &secret_ : nullptr;
    });

    envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config config;
    config.mutable_server_id()->set_inline_string("server");
    config.set_nonce_length_bytes(10);
    config.set_unencrypted_mode(GetParam());
    config.mutable_encryption_parameters()->set_name(kSecretName);
    config.mutable_encryption_parameters()->mutable_sds_config();
    auto result = Factory::create(config, factory_context_);
    ASSERT_OK(result.status());
    factory_ = std::move(result.value());
  }

  absl::Status applySecret(uint8_t version, const std::string& key = "0123456789abcdef") {
    auto candidate = encryptionParamaters(version, key);
    RETURN_IF_NOT_OK(validation_callback_(candidate.generic_secret()));
    secret_ = candidate.generic_secret();
    has_secret_ = true;
    return update_callback_();
  }

  quic::QuicConnectionId nextConnectionId() {
    auto generator = createTypedIdGenerator(*factory_);
    auto connection_id = generator->GenerateNextConnectionId(quic::QuicConnectionId{});
    EXPECT_TRUE(connection_id.has_value());
    return connection_id.value_or(quic::QuicConnectionId{});
  }

  // The server ID and nonce in an encrypted `connection_id`, decrypted with `version` and `key`.
  static std::string decrypt(const quic::QuicConnectionId& connection_id, uint8_t version,
                             absl::string_view key) {
    auto config = quic::LoadBalancerConfig::Create(version, 6, 10, key);
    EXPECT_TRUE(config.has_value());
    uint8_t plaintext[quic::kLoadBalancerBlockSize];
    EXPECT_TRUE(config->BlockDecrypt(reinterpret_cast<const uint8_t*>(connection_id.data() + 1),
                                     plaintext));
    return {reinterpret_cast<const char*>(plaintext), sizeof(plaintext)};
  }

  // The nonce in a decrypted connection ID, as the QUICHE encoder writes it: the low 8
  // bytes, then the rest, in host byte order.
  static absl::uint128 nonce(absl::string_view plaintext) {
    uint64_t low = 0;
    uint16_t high = 0;
    memcpy(&low, plaintext.data() + 6, sizeof(low));
    memcpy(&high, plaintext.data() + 6 + sizeof(low), sizeof(high));
    return absl::MakeUint128(TestUtility::flipOrder(low), TestUtility::flipOrder(high));
  }

  void expectConnectionId(uint8_t version, absl::string_view key = "0123456789abcdef") {
    const auto connection_id = nextConnectionId();
    EXPECT_EQ(static_cast<uint8_t>(connection_id.data()[0]) >> quic::kConnectionIdLengthBits,
              version);
    ASSERT_EQ(connection_id.length(), 18);
    if (GetParam()) {
      EXPECT_EQ(absl::string_view(connection_id.data() + 1, 6), "server");
    } else {
      EXPECT_EQ(decrypt(connection_id, version, key).substr(0, 6), "server");
    }
  }

  using SecretType = envoy::extensions::transport_sockets::tls::v3::GenericSecret;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  std::shared_ptr<testing::StrictMock<Secret::MockGenericSecretConfigProvider>> secret_provider_ =
      std::make_shared<testing::StrictMock<Secret::MockGenericSecretConfigProvider>>();
  SecretType secret_;
  bool has_secret_{false};
  std::function<absl::Status(const SecretType&)> validation_callback_;
  std::function<absl::Status()> update_callback_;
  std::unique_ptr<Factory> factory_;
};

INSTANTIATE_TEST_SUITE_P(EncryptionModes, QuicLbSecretUpdateTest, testing::Bool());

TEST_P(QuicLbSecretUpdateTest, IdenticalUpdateIsANoop) {
  initialize(true);
  expectConnectionId(0);
  EXPECT_LOG_NOT_CONTAINS("warn", "'encryption_key' changed", EXPECT_OK(applySecret(0)));
  expectConnectionId(0);
  if (GetParam()) {
    return; // Unencrypted mode hides the nonce behind a hash.
  }
  // The encoder was not touched: a new config would have started from a new random nonce.
  const auto before = nonce(decrypt(nextConnectionId(), 0, "0123456789abcdef"));
  EXPECT_OK(applySecret(0));
  const auto after = nonce(decrypt(nextConnectionId(), 0, "0123456789abcdef"));
  EXPECT_EQ(after, before + 1);
}

TEST_P(QuicLbSecretUpdateTest, SameVersionWithDifferentKeyIsApplied) {
  initialize(true);
  const auto candidate = encryptionParamaters(0, "fedcba9876543210");
  EXPECT_OK(validation_callback_(candidate.generic_secret()));
  if (GetParam()) {
    // The key is not used in unencrypted mode, so nothing changes.
    EXPECT_LOG_NOT_CONTAINS("warn", "'encryption_key' changed",
                            EXPECT_OK(applySecret(0, "fedcba9876543210")));
    expectConnectionId(0);
    return;
  }
  EXPECT_LOG_CONTAINS("warn", "'encryption_key' changed without changing 'configuration_version' 0",
                      EXPECT_OK(applySecret(0, "fedcba9876543210")));
  expectConnectionId(0, "fedcba9876543210");
  EXPECT_NE(decrypt(nextConnectionId(), 0, "0123456789abcdef").substr(0, 6), "server");

  // Applied again, the same key and version are a no-op.
  EXPECT_LOG_NOT_CONTAINS("warn", "'encryption_key' changed",
                          EXPECT_OK(applySecret(0, "fedcba9876543210")));
  expectConnectionId(0, "fedcba9876543210");

  // Rotating to another version, and back to a previous one, still works.
  EXPECT_OK(applySecret(1, "fedcba9876543210"));
  expectConnectionId(1, "fedcba9876543210");
  EXPECT_OK(applySecret(0, "0123456789abcdef"));
  expectConnectionId(0, "0123456789abcdef");
}

TEST_P(QuicLbSecretUpdateTest, DeferredSecretInitialization) {
  initialize(false);
  EXPECT_EQ(applySecret(0, "bad").code(), absl::StatusCode::kInvalidArgument);
  EXPECT_OK(applySecret(0));
  expectConnectionId(0);
  EXPECT_OK(applySecret(0, "fedcba9876543210"));
  expectConnectionId(0, "fedcba9876543210");
}

TEST(QuicLbTest, EmptySecretCallback) {
  uint8_t id_data[] = {0xab, 0xcd, 0xef, 0x12, 0x34, 0x56};
  envoy::extensions::quic::connection_id_generator::quic_lb::v3::Config cfg;
  cfg.mutable_server_id()->set_inline_bytes(id_data, sizeof(id_data));
  cfg.set_nonce_length_bytes(10);
  cfg.mutable_encryption_parameters()->set_name(kSecretName);
  cfg.mutable_encryption_parameters()->mutable_sds_config();

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  auto secret_mgr_unique = std::make_unique<Secret::MockSecretManager>();
  Secret::MockSecretManager* secret_manager = secret_mgr_unique.get();
  factory_context.server_factory_context_.secret_manager_ = std::move(secret_mgr_unique);
  auto secret_provider = std::make_shared<Secret::MockGenericSecretConfigProvider>();

  EXPECT_CALL(*secret_manager, findOrCreateGenericSecretProvider(_, _, _, _, _))
      .WillOnce(testing::Return(secret_provider));

  EXPECT_CALL(*secret_provider, addValidationCallback(_));
  std::function<absl::Status()> update_callback;
  EXPECT_CALL(*secret_provider, addUpdateCallback(_))
      .WillOnce([&](std::function<absl::Status()> cb) {
        update_callback = cb;
        return nullptr;
      });
  EXPECT_CALL(*secret_provider, secret()).WillRepeatedly(testing::Return(nullptr));

  absl::StatusOr<std::unique_ptr<Factory>> factory_or_status =
      Factory::create(cfg, factory_context);
  EXPECT_OK(factory_or_status);

  auto status = update_callback();
  EXPECT_EQ(status.message(), "secret update callback called with empty secret");
}

} // namespace QuicLb
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
