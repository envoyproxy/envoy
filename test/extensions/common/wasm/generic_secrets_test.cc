#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/secret.pb.h"
#include "envoy/extensions/wasm/v3/wasm.pb.h"
#include "envoy/extensions/wasm/v3/wasm.pb.validate.h"

#include "source/common/init/manager_impl.h"
#include "source/common/init/watcher_impl.h"
#include "source/extensions/common/wasm/generic_secrets.h"

#include "test/mocks/init/mocks.h"
#include "test/mocks/secret/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {
namespace {

using GenericSecretProto = envoy::extensions::transport_sockets::tls::v3::GenericSecret;
using SecretProto = envoy::extensions::transport_sockets::tls::v3::Secret;

class GenericSecretsTest : public testing::Test {
protected:
  void addStaticSecret(const std::string& yaml) {
    SecretProto secret;
    TestUtility::loadFromYaml(yaml, secret);
    ASSERT_OK(context_.secretManager().addStaticSecret(secret));
  }

  envoy::extensions::wasm::v3::PluginConfig makeConfig(const std::string& yaml) {
    envoy::extensions::wasm::v3::PluginConfig config;
    TestUtility::loadFromYaml(yaml, config);
    return config;
  }

  absl::StatusOr<GenericSecretsSharedPtr>
  create(const std::string& yaml, OptRef<Init::Manager> init_manager = std::nullopt) {
    return GenericSecrets::create(makeConfig(yaml), context_, init_manager);
  }

  // Replaces the secret manager with a mock that returns `provider` for the SDS secret "api-key",
  // and checks the init manager the subscription is created with. The subscription warms exactly
  // when it joins an init manager.
  void expectSdsSubscription(std::shared_ptr<Secret::MockGenericSecretConfigProvider> provider,
                             Init::Manager* expected_init_manager) {
    auto secret_manager = std::make_unique<NiceMock<Secret::MockSecretManager>>();
    EXPECT_CALL(*secret_manager,
                findOrCreateGenericSecretProvider(
                    _, "api-key", _,
                    testing::Truly([expected_init_manager](OptRef<Init::Manager> manager) {
                      return expected_init_manager == nullptr
                                 ? !manager.has_value()
                                 : manager.has_value() && &manager.ref() == expected_init_manager;
                    }),
                    expected_init_manager != nullptr))
        .WillOnce(Return(provider));
    context_.secret_manager_ = std::move(secret_manager);
  }

  static constexpr absl::string_view SdsConfig = R"EOF(
name: plugin
generic_secrets:
  key:
    name: api-key
    sds_config:
      ads: {}
)EOF";

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<Init::MockManager> init_manager_;
};

TEST_F(GenericSecretsTest, NoSecretsDeclared) {
  auto secrets = create("name: plugin");
  ASSERT_OK(secrets);
  EXPECT_EQ(nullptr, secrets.value());
}

TEST_F(GenericSecretsTest, StaticSingleValueSecret) {
  addStaticSecret(R"EOF(
name: api-key
generic_secret:
  secret:
    inline_string: "s3cr3t"
)EOF");

  auto secrets = create(R"EOF(
name: plugin
generic_secrets:
  key:
    name: api-key
)EOF");
  ASSERT_OK(secrets);
  ASSERT_NE(nullptr, secrets.value());

  const OptRef<const std::string> value = secrets.value()->get("key", "");
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ("s3cr3t", *value);
  // Declared aliases are looked up by alias, never by the underlying secret name.
  EXPECT_FALSE(secrets.value()->get("api-key", "").has_value());
  EXPECT_FALSE(secrets.value()->get("other", "").has_value());
}

TEST_F(GenericSecretsTest, StaticMultiEntrySecret) {
  addStaticSecret(R"EOF(
name: credentials
generic_secret:
  secrets:
    client_id:
      inline_string: "id"
    client_secret:
      inline_string: "secret"
)EOF");

  auto secrets = create(R"EOF(
name: plugin
generic_secrets:
  oauth:
    name: credentials
)EOF");
  ASSERT_OK(secrets);

  EXPECT_EQ("id", *secrets.value()->get("oauth", "client_id"));
  EXPECT_EQ("secret", *secrets.value()->get("oauth", "client_secret"));
  // Unknown entries and the single value of a multi-entry secret are empty, not missing.
  EXPECT_EQ("", *secrets.value()->get("oauth", "absent"));
  EXPECT_EQ("", *secrets.value()->get("oauth", ""));
}

TEST_F(GenericSecretsTest, UnknownStaticSecret) {
  auto secrets = create(R"EOF(
name: plugin
generic_secrets:
  key:
    name: does-not-exist
)EOF");
  EXPECT_FALSE(secrets.ok());
  EXPECT_THAT(secrets.status().message(),
              testing::HasSubstr("refers to an unknown static secret 'does-not-exist'"));
}

TEST_F(GenericSecretsTest, UnreadableStaticSecret) {
  addStaticSecret(R"EOF(
name: api-key
generic_secret:
  secret:
    environment_variable: ENVOY_WASM_GENERIC_SECRETS_TEST_UNDEFINED
)EOF");

  auto secrets = create(R"EOF(
name: plugin
generic_secrets:
  key:
    name: api-key
)EOF");
  EXPECT_FALSE(secrets.ok());
  EXPECT_EQ(absl::StatusCode::kInvalidArgument, secrets.status().code());
  EXPECT_THAT(secrets.status().message(), testing::StartsWith("generic secret 'key': "));
  EXPECT_THAT(secrets.status().message(),
              testing::HasSubstr("ENVOY_WASM_GENERIC_SECRETS_TEST_UNDEFINED"));
}

// get_generic_secret splits its argument at the first NUL byte, so a name containing one could
// never be read.
TEST_F(GenericSecretsTest, NameWithNulIsRejected) {
  envoy::extensions::wasm::v3::PluginConfig config;
  (*config.mutable_generic_secrets())["api-key"].set_name("api-key");
  TestUtility::validate(config);

  (*config.mutable_generic_secrets())[std::string("api\0key", 7)].set_name("api-key");
  EXPECT_THROW_WITH_REGEX(TestUtility::validate(config), ProtoValidationException,
                          "PluginConfigValidationError.GenericSecrets");
}

TEST_F(GenericSecretsTest, SdsSecretJoinsInitManagerAndIsUpdatedInPlace) {
  auto provider = std::make_shared<NiceMock<Secret::MockGenericSecretConfigProvider>>();
  GenericSecretProto current;
  ON_CALL(*provider, secret()).WillByDefault(Return(nullptr));
  std::function<absl::Status()> update_callback;
  EXPECT_CALL(*provider, addUpdateCallback(_)).WillOnce([&](std::function<absl::Status()> cb) {
    update_callback = std::move(cb);
    return nullptr;
  });
  expectSdsSubscription(provider, &init_manager_);

  auto secrets = create(std::string(SdsConfig), init_manager_);
  ASSERT_OK(secrets);

  // Declared but not delivered yet.
  ASSERT_TRUE(secrets.value()->get("key", "").has_value());
  EXPECT_EQ("", *secrets.value()->get("key", ""));

  current.mutable_secret()->set_inline_string("v1");
  ON_CALL(*provider, secret()).WillByDefault(Return(&current));
  ASSERT_OK(update_callback());
  EXPECT_EQ("v1", *secrets.value()->get("key", ""));

  current.mutable_secret()->set_inline_string("v2");
  ASSERT_OK(update_callback());
  EXPECT_EQ("v2", *secrets.value()->get("key", ""));
}

TEST_F(GenericSecretsTest, SdsSecretWithoutInitManager) {
  auto provider = std::make_shared<NiceMock<Secret::MockGenericSecretConfigProvider>>();
  GenericSecretProto current;
  current.mutable_secret()->set_inline_string("v1");
  ON_CALL(*provider, secret()).WillByDefault(Return(&current));
  expectSdsSubscription(provider, nullptr);

  auto secrets = create(std::string(SdsConfig));
  ASSERT_OK(secrets);
  EXPECT_EQ("v1", *secrets.value()->get("key", ""));
}

// A plugin created without an init manager must not mark the secret as ready for other users that
// are still waiting for it, e.g. a listener that is warming with the same SDS secret.
TEST_F(GenericSecretsTest, SdsSecretWithoutInitManagerDoesNotUnblockWarmingUsers) {
  envoy::config::core::v3::ConfigSource config_source;
  config_source.mutable_ads();

  Init::ManagerImpl listener_init_manager("listener");
  auto warming_provider = context_.secretManager().findOrCreateGenericSecretProvider(
      config_source, "api-key", context_, listener_init_manager, /*warm=*/true);
  ASSERT_NE(nullptr, warming_provider);
  bool listener_ready = false;
  Init::WatcherImpl watcher("listener", [&listener_ready] { listener_ready = true; });
  listener_init_manager.initialize(watcher);
  EXPECT_FALSE(listener_ready);

  auto secrets = create(std::string(SdsConfig));
  ASSERT_OK(secrets);
  ASSERT_NE(nullptr, secrets.value());

  // The listener keeps waiting for the secret.
  EXPECT_FALSE(listener_ready);
  EXPECT_EQ(Init::Manager::State::Initializing, listener_init_manager.state());
}

} // namespace
} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy
