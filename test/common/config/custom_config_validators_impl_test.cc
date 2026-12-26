#include "source/common/config/custom_config_validators_impl.h"
#include "source/common/config/resource_name.h"

#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/server/instance.h"
#include "test/test_common/registry.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Config {
namespace {

class FakeConfigValidator : public ConfigValidator {
public:
  FakeConfigValidator(bool should_reject, absl::string_view type_url)
      : should_reject_(should_reject), type_url_(type_url) {}

  // ConfigValidator
  absl::string_view typeUrl() const override { return type_url_; }

  void validate(const Server::Instance&,
                const std::vector<Envoy::Config::DecodedResourcePtr>&) override {
    if (should_reject_) {
      throw EnvoyException("Emulating fake action throw exception (SotW)");
    }
  }

  void validate(const Server::Instance&, const std::vector<Envoy::Config::DecodedResourcePtr>&,
                const Protobuf::RepeatedPtrField<std::string>&) override {
    if (should_reject_) {
      throw EnvoyException("Emulating fake action throw exception (Delta)");
    }
  }

  bool should_reject_;
  const std::string type_url_;
};

class FakeConfigValidatorFactory : public ConfigValidatorFactory {
public:
  FakeConfigValidatorFactory(bool should_reject) : should_reject_(should_reject) {}

  ConfigValidatorPtr createConfigValidator(const Protobuf::Any&,
                                           ProtobufMessage::ValidationVisitor&) override {
    return std::make_unique<FakeConfigValidator>(
        should_reject_, Envoy::Config::getTypeUrl<envoy::config::cluster::v3::Cluster>());
  }

  Envoy::ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    // Using Struct instead of a custom empty config proto. This is only allowed in tests.
    return should_reject_ ? ProtobufTypes::MessagePtr{new Envoy::Protobuf::Struct()}
                          : ProtobufTypes::MessagePtr{new Envoy::Protobuf::Value()};
  }

  std::string name() const override {
    return absl::StrCat(category(), ".fake_config_validator_",
                        should_reject_ ? "reject" : "accept");
  }

  bool should_reject_;
};

// A factory whose validator targets a type url derived from the typed configuration. The created
// validator reports ClusterLoadAssignment, so a test can prove the instance's typeUrl() is what
// keys the validator rather than any fixed default.
class ConfigDependentFakeConfigValidatorFactory : public ConfigValidatorFactory {
public:
  ConfigValidatorPtr createConfigValidator(const Protobuf::Any&,
                                           ProtobufMessage::ValidationVisitor&) override {
    return std::make_unique<FakeConfigValidator>(
        true, Envoy::Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
  }

  Envoy::ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    // Using StringValue instead of a custom empty config proto. This is only allowed in tests.
    return ProtobufTypes::MessagePtr{new Envoy::Protobuf::StringValue()};
  }

  std::string name() const override {
    return "envoy.config.validators.fake_config_dependent_validator";
  }
};

// A validator that leaves typeUrl() at the empty default, modeling an unmigrated extension.
class NoTypeUrlFakeConfigValidator : public ConfigValidator {
public:
  void validate(const Server::Instance&,
                const std::vector<Envoy::Config::DecodedResourcePtr>&) override {
    throw EnvoyException("Emulating fake action throw exception (SotW)");
  }

  void validate(const Server::Instance&, const std::vector<Envoy::Config::DecodedResourcePtr>&,
                const Protobuf::RepeatedPtrField<std::string>&) override {
    throw EnvoyException("Emulating fake action throw exception (Delta)");
  }
};

// An unmigrated factory whose validator reports an empty type url, so keying falls back to the
// deprecated factory typeUrl().
class LegacyFakeConfigValidatorFactory : public ConfigValidatorFactory {
public:
  ConfigValidatorPtr createConfigValidator(const Protobuf::Any&,
                                           ProtobufMessage::ValidationVisitor&) override {
    return std::make_unique<NoTypeUrlFakeConfigValidator>();
  }

  Envoy::ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    // Using BoolValue instead of a custom empty config proto. This is only allowed in tests.
    return ProtobufTypes::MessagePtr{new Envoy::Protobuf::BoolValue()};
  }

  std::string name() const override {
    return "envoy.config.validators.legacy_fake_config_validator";
  }

  std::string typeUrl() const override {
    return Envoy::Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>();
  }
};

class CustomConfigValidatorsImplTest : public testing::Test {
public:
  CustomConfigValidatorsImplTest()
      : factory_accept_(false), factory_reject_(true), register_factory_accept_(factory_accept_),
        register_factory_reject_(factory_reject_),
        register_config_dependent_factory_(config_dependent_factory_),
        register_legacy_factory_(legacy_factory_) {}

  static envoy::config::core::v3::TypedExtensionConfig parseConfig(const std::string& config) {
    envoy::config::core::v3::TypedExtensionConfig proto;
    TestUtility::loadFromYaml(config, proto);
    return proto;
  }

  FakeConfigValidatorFactory factory_accept_;
  FakeConfigValidatorFactory factory_reject_;
  ConfigDependentFakeConfigValidatorFactory config_dependent_factory_;
  LegacyFakeConfigValidatorFactory legacy_factory_;
  Registry::InjectFactory<ConfigValidatorFactory> register_factory_accept_;
  Registry::InjectFactory<ConfigValidatorFactory> register_factory_reject_;
  Registry::InjectFactory<ConfigValidatorFactory> register_config_dependent_factory_;
  Registry::InjectFactory<ConfigValidatorFactory> register_legacy_factory_;
  testing::NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;
  const testing::NiceMock<Server::MockInstance> server_;
  const std::string type_url_{Envoy::Config::getTypeUrl<envoy::config::cluster::v3::Cluster>()};

  static constexpr char AcceptValidatorConfig[] = R"EOF(
      name: envoy.config.validators.fake_config_validator_accept
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Value
  )EOF";
  static constexpr char RejectValidatorConfig[] = R"EOF(
      name: envoy.config.validators.fake_config_validator_reject
      typed_config:
        "@type": type.googleapis.com/google.protobuf.Struct
  )EOF";
  static constexpr char ConfigDependentValidatorConfig[] = R"EOF(
      name: envoy.config.validators.fake_config_dependent_validator
      typed_config:
        "@type": type.googleapis.com/google.protobuf.StringValue
        value: endpoint
  )EOF";
  static constexpr char LegacyValidatorConfig[] = R"EOF(
      name: envoy.config.validators.legacy_fake_config_validator
      typed_config:
        "@type": type.googleapis.com/google.protobuf.BoolValue
  )EOF";
};

// Validates that empty config that has no validators is always accepted.
TEST_F(CustomConfigValidatorsImplTest, EmptyConfigValidator) {
  const Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig> empty_list;
  CustomConfigValidatorsImpl validators(validation_visitor_, server_, empty_list);
  {
    const std::vector<DecodedResourcePtr> resources;
    validators.executeValidators(type_url_, resources);
  }
  {
    const std::vector<DecodedResourcePtr> added_resources;
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    validators.executeValidators(type_url_, added_resources, removed_resources);
  }
}

// Validates that a config that creates a validator that accepts does so.
TEST_F(CustomConfigValidatorsImplTest, AcceptConfigValidator) {
  Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig> configs_list;
  auto* entry = configs_list.Add();
  *entry = parseConfig(AcceptValidatorConfig);
  CustomConfigValidatorsImpl validators(validation_visitor_, server_, configs_list);
  {
    const std::vector<DecodedResourcePtr> resources;
    validators.executeValidators(type_url_, resources);
  }
  {
    const std::vector<DecodedResourcePtr> added_resources;
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    validators.executeValidators(type_url_, added_resources, removed_resources);
  }
}

// Validates that a config that creates a validator that rejects throws an exception.
TEST_F(CustomConfigValidatorsImplTest, RejectConfigValidator) {
  Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig> configs_list;
  auto* entry = configs_list.Add();
  *entry = parseConfig(RejectValidatorConfig);
  CustomConfigValidatorsImpl validators(validation_visitor_, server_, configs_list);
  {
    const std::vector<DecodedResourcePtr> resources;
    EXPECT_THROW_WITH_MESSAGE(validators.executeValidators(type_url_, resources), EnvoyException,
                              "Emulating fake action throw exception (SotW)");
  }
  {
    const std::vector<DecodedResourcePtr> added_resources;
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    EXPECT_THROW_WITH_MESSAGE(
        validators.executeValidators(type_url_, added_resources, removed_resources), EnvoyException,
        "Emulating fake action throw exception (Delta)");
  }
}

// Validates that a config that contains a validator that accepts, followed
// by a validator that rejects, throws an exception.
TEST_F(CustomConfigValidatorsImplTest, AcceptThenRejectConfigValidators) {
  Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig> configs_list;
  auto* entry1 = configs_list.Add();
  *entry1 = parseConfig(AcceptValidatorConfig);
  auto* entry2 = configs_list.Add();
  *entry2 = parseConfig(RejectValidatorConfig);
  CustomConfigValidatorsImpl validators(validation_visitor_, server_, configs_list);
  {
    const std::vector<DecodedResourcePtr> resources;
    EXPECT_THROW_WITH_MESSAGE(validators.executeValidators(type_url_, resources), EnvoyException,
                              "Emulating fake action throw exception (SotW)");
  }
  {
    const std::vector<DecodedResourcePtr> added_resources;
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    EXPECT_THROW_WITH_MESSAGE(
        validators.executeValidators(type_url_, added_resources, removed_resources), EnvoyException,
        "Emulating fake action throw exception (Delta)");
  }
}

// Validates that a config that creates a validator that rejects on
// different type_url isn't rejected.
TEST_F(CustomConfigValidatorsImplTest, ReturnFalseDifferentTypeConfigValidator) {
  const std::string type_url{
      Envoy::Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>()};
  Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig> configs_list;
  auto* entry = configs_list.Add();
  *entry = parseConfig(RejectValidatorConfig);
  CustomConfigValidatorsImpl validators(validation_visitor_, server_, configs_list);
  {
    const std::vector<DecodedResourcePtr> resources;
    validators.executeValidators(type_url, resources);
  }
  {
    const std::vector<DecodedResourcePtr> added_resources;
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    validators.executeValidators(type_url, added_resources, removed_resources);
  }
}

// A validator is keyed under the type url reported by its instance typeUrl().
TEST_F(CustomConfigValidatorsImplTest, UsesConfigDependentTypeUrl) {
  const std::string endpoint_type_url{
      Envoy::Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>()};
  Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig> configs_list;
  auto* entry = configs_list.Add();
  *entry = parseConfig(ConfigDependentValidatorConfig);
  CustomConfigValidatorsImpl validators(validation_visitor_, server_, configs_list);
  EXPECT_TRUE(validators.hasValidatorsForType(endpoint_type_url));
  EXPECT_FALSE(validators.hasValidatorsForType(type_url_));

  // Base CustomConfigValidators::hasValidatorsForType() defaults to true (fail-safe).
  class MinimalValidators : public CustomConfigValidators {
  public:
    void executeValidators(absl::string_view, const std::vector<DecodedResourcePtr>&) override {}
    void executeValidators(absl::string_view, const std::vector<DecodedResourcePtr>&,
                           const Protobuf::RepeatedPtrField<std::string>&) override {}
  };
  MinimalValidators minimal;
  EXPECT_TRUE(minimal.hasValidatorsForType(type_url_));
  {
    const std::vector<DecodedResourcePtr> resources;
    validators.executeValidators(type_url_, resources);
    EXPECT_THROW_WITH_MESSAGE(validators.executeValidators(endpoint_type_url, resources),
                              EnvoyException, "Emulating fake action throw exception (SotW)");
  }
  {
    const std::vector<DecodedResourcePtr> added_resources;
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    validators.executeValidators(type_url_, added_resources, removed_resources);
    EXPECT_THROW_WITH_MESSAGE(
        validators.executeValidators(endpoint_type_url, added_resources, removed_resources),
        EnvoyException, "Emulating fake action throw exception (Delta)");
  }
}

// A validator with an empty instance typeUrl() is keyed under the deprecated factory typeUrl().
TEST_F(CustomConfigValidatorsImplTest, FallsBackToDeprecatedFactoryTypeUrl) {
  const std::string endpoint_type_url{
      Envoy::Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>()};
  Protobuf::RepeatedPtrField<envoy::config::core::v3::TypedExtensionConfig> configs_list;
  auto* entry = configs_list.Add();
  *entry = parseConfig(LegacyValidatorConfig);
  CustomConfigValidatorsImpl validators(validation_visitor_, server_, configs_list);
  {
    const std::vector<DecodedResourcePtr> resources;
    validators.executeValidators(type_url_, resources);
    EXPECT_THROW_WITH_MESSAGE(validators.executeValidators(endpoint_type_url, resources),
                              EnvoyException, "Emulating fake action throw exception (SotW)");
  }
  {
    const std::vector<DecodedResourcePtr> added_resources;
    const Protobuf::RepeatedPtrField<std::string> removed_resources;
    validators.executeValidators(type_url_, added_resources, removed_resources);
    EXPECT_THROW_WITH_MESSAGE(
        validators.executeValidators(endpoint_type_url, added_resources, removed_resources),
        EnvoyException, "Emulating fake action throw exception (Delta)");
  }
}

} // namespace
} // namespace Config
} // namespace Envoy
