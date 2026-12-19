#include <optional>

#include "envoy/extensions/transport_sockets/tls/v3/secret.pb.h"
#include "envoy/http/filter.h"
#include "envoy/http/filter_factory.h"
#include "envoy/server/lifecycle_notifier.h"

#include "source/common/common/base64.h"
#include "source/common/common/hex.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/http/filter_manager.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/common/wasm/generic_secrets.h"
#include "source/extensions/common/wasm/wasm.h"

#include "test/extensions/common/wasm/wasm_runtime.h"
#include "test/mocks/local_reply/mocks.h"
#include "test/mocks/secret/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/server/server_lifecycle_notifier.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"
#include "test/test_common/wasm_base.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "include/proxy-wasm/bytecode_util.h"
#include "openssl/bytestring.h"
#include "openssl/hmac.h"
#include "openssl/sha.h"
#include "wasm_runtime.h"
#include "zlib.h"

using StageCallbackWithCompletion =
    Envoy::Server::ServerLifecycleNotifier::StageCallbackWithCompletion;
using testing::AtMost;
using testing::Eq;
using testing::HasSubstr;
using testing::MatchesRegex;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {

std::string sha256(absl::string_view data) {
  std::vector<uint8_t> digest(SHA256_DIGEST_LENGTH);
  EVP_MD_CTX* ctx(EVP_MD_CTX_new());
  auto rc = EVP_DigestInit(ctx, EVP_sha256());
  RELEASE_ASSERT(rc == 1, "Failed to init digest context");
  rc = EVP_DigestUpdate(ctx, data.data(), data.size());
  RELEASE_ASSERT(rc == 1, "Failed to update digest");
  rc = EVP_DigestFinal(ctx, digest.data(), nullptr);
  RELEASE_ASSERT(rc == 1, "Failed to finalize digest");
  EVP_MD_CTX_free(ctx);
  return {reinterpret_cast<const char*>(&digest[0]), digest.size()};
}

class TestContext : public ::Envoy::Extensions::Common::Wasm::Context {
public:
  using ::Envoy::Extensions::Common::Wasm::Context::Context;
  ~TestContext() override = default;
  using ::Envoy::Extensions::Common::Wasm::Context::log;
  proxy_wasm::WasmResult log(uint32_t level, std::string_view message) override {
    std::cerr << message << "\n";
    log_(static_cast<spdlog::level::level_enum>(level), toAbslStringView(message));
    Extensions::Common::Wasm::Context::log(static_cast<spdlog::level::level_enum>(level), message);
    return proxy_wasm::WasmResult::Ok;
  }
  MOCK_METHOD(void, log_, (spdlog::level::level_enum level, absl::string_view message));
};

class WasmCommonTest : public testing::TestWithParam<std::tuple<std::string, std::string>> {
public:
  void SetUp() override { // NOLINT(readability-identifier-naming)
    Logger::Registry::getLog(Logger::Id::wasm).set_level(spdlog::level::debug);
    clearCodeCacheForTesting();

    api_ = Api::createApiForTest(stats_store_);
    dispatcher_ = api_->allocateDispatcher("wasm_test");
    scope_ = stats_store_.createScope("wasm.");
  }

  void loadTestModule(absl::string_view module, std::optional<bool> allow_precompiled) {
    envoy::extensions::wasm::v3::PluginConfig plugin_config;
    auto* vm_config = plugin_config.mutable_vm_config();
    vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
    vm_config->mutable_configuration()->set_value("source-canary");
    if (allow_precompiled.has_value()) {
      vm_config->set_allow_precompiled(*allow_precompiled);
    }
    const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/", module)));
    ASSERT_FALSE(code.empty());
    auto plugin = std::make_shared<Plugin>(plugin_config, local_info_);
    auto wasm = std::make_shared<Wasm>(plugin->wasmConfig(), "", scope_, *api_, cluster_manager_,
                                       *dispatcher_);
    if (allow_precompiled.value_or(false)) {
      std::string_view precompiled;
      ASSERT_TRUE(proxy_wasm::BytecodeUtil::getCustomSection(
          code, wasm->wasm_vm()->getPrecompiledSectionName(), precompiled));
      ASSERT_FALSE(precompiled.empty());
      // V8::load exclusively deserializes when given a nonempty precompiled section;
      // it returns false on rejection rather than falling back to compiling the source.
      // Verified against proxy-wasm-cpp-host 0.0.0-260704-f2db56a.envoy.1 (upstream f2db56a).
      // If the host reintroduces a source-compilation fallback, this test will false-pass
      // and must be revisited.
    }
    ASSERT_TRUE(wasm->load(code, vm_config->allow_precompiled()));
    ASSERT_TRUE(wasm->initialize());
    EXPECT_LOG_CONTAINS("info", "on_vm_start source-canary",
                        ASSERT_NE(wasm->start(plugin), nullptr));
  }

  Upstream::MockClusterManager cluster_manager_;
  Stats::IsolatedStoreImpl stats_store_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  Stats::ScopeSharedPtr scope_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  NiceMock<Server::MockServerLifecycleNotifier> lifecycle_notifier_;
  RemoteAsyncDataProviderPtr remote_data_provider_;
};

// Intentionally retain the full matrix: this is the primary cross-runtime coverage after
// other suites were trimmed to the first sandbox runtime.
INSTANTIATE_TEST_SUITE_P(Runtimes, WasmCommonTest,
                         Envoy::Extensions::Common::Wasm::runtime_and_cpp_values,
                         Envoy::Extensions::Common::Wasm::wasmTestParamsToString);

TEST_P(WasmCommonTest, LoadFromSourceWithoutPrecompiled) {
  if (std::get<0>(GetParam()) == "null") {
    GTEST_SKIP() << "Requires a sandbox runtime";
  }
  loadTestModule("test_cpp_source.wasm", std::nullopt);
}

TEST_P(WasmCommonTest, PrecompiledSectionStrippedWhenNotAllowed) {
  if (std::get<0>(GetParam()) == "null") {
    GTEST_SKIP() << "Requires a sandbox runtime";
  }
  if (std::get<0>(GetParam()) != "v8") {
    loadTestModule("test_cpp.wasm", false);
    return;
  }

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto* vm_config = plugin_config.mutable_vm_config();
  vm_config->set_runtime("envoy.wasm.runtime.v8");
  vm_config->mutable_configuration()->set_value("source-canary");
  std::string code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm"));
  ASSERT_FALSE(code.empty());
  auto plugin = std::make_shared<Plugin>(plugin_config, local_info_);
  auto make_wasm = [&] {
    return std::make_shared<Wasm>(plugin->wasmConfig(), "", scope_, *api_, cluster_manager_,
                                  *dispatcher_);
  };
  auto wasm = make_wasm();
  std::string_view precompiled;
  ASSERT_TRUE(proxy_wasm::BytecodeUtil::getCustomSection(
      code, wasm->wasm_vm()->getPrecompiledSectionName(), precompiled));
  ASSERT_FALSE(precompiled.empty());

  // proxy-wasm-cpp-host 0.0.0-260704-f2db56a.envoy.1 passes this payload to V8 14.6.202.10's
  // wasm::Module::deserialize (src/wasm/c-api.cc): [LEB128 wire size][wire bytes][native module].
  // Preserve the size (trusted before allocation) and wire bytes; flip only the native magic.
  // HeaderMatches in src/wasm/wasm-serialization.cc rejects it before decoding the wire bytes
  // or reading native-code sizes, even if the module is already cached.
  uint64_t wire_size = 0;
  size_t prefix_size = 0;
  for (uint32_t shift = 0;; shift += 7) {
    ASSERT_LT(prefix_size, precompiled.size());
    ASSERT_LT(shift, 64);
    const auto byte = static_cast<uint8_t>(precompiled[prefix_size++]);
    ASSERT_TRUE(shift != 63 || byte <= 1);
    wire_size |= static_cast<uint64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) {
      break;
    }
  }
  ASSERT_LT(wire_size, precompiled.size() - prefix_size);
  ASSERT_GE(precompiled.size() - prefix_size - wire_size, sizeof(uint32_t));
  const size_t native_offset = precompiled.data() - code.data() + prefix_size + wire_size;
  code[native_offset] ^= 1;

  ASSERT_TRUE(wasm->load(code, /*allow_precompiled=*/false));
  ASSERT_TRUE(wasm->initialize());
  EXPECT_LOG_CONTAINS("info", "on_vm_start source-canary", ASSERT_NE(wasm->start(plugin), nullptr));

  auto wasm_precompiled = make_wasm();
  EXPECT_FALSE(wasm_precompiled->load(code, /*allow_precompiled=*/true));
}

TEST_P(WasmCommonTest, PrecompiledModuleIsUsedWhenAllowed) {
  if (std::get<0>(GetParam()) != "v8") {
    GTEST_SKIP() << "Requires V8 precompiled modules";
  }
  loadTestModule("test_cpp.wasm", true);
}

TEST_P(WasmCommonTest, WasmFailState) {
  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);

  auto wasm = std::make_shared<WasmHandle>(std::make_unique<Wasm>(
      plugin->wasmConfig(), "", scope_, *api_, cluster_manager_, *dispatcher_));
  auto wasm_base = std::dynamic_pointer_cast<proxy_wasm::WasmHandleBase>(wasm);
  wasm->wasm()->setFailStateForTesting(proxy_wasm::FailState::UnableToCreateVm);
  EXPECT_EQ(toWasmEvent(wasm_base), WasmEvent::UnableToCreateVm);
  wasm->wasm()->setFailStateForTesting(proxy_wasm::FailState::UnableToCloneVm);
  EXPECT_EQ(toWasmEvent(wasm_base), WasmEvent::UnableToCloneVm);
  wasm->wasm()->setFailStateForTesting(proxy_wasm::FailState::MissingFunction);
  EXPECT_EQ(toWasmEvent(wasm_base), WasmEvent::MissingFunction);
  wasm->wasm()->setFailStateForTesting(proxy_wasm::FailState::UnableToInitializeCode);
  EXPECT_EQ(toWasmEvent(wasm_base), WasmEvent::UnableToInitializeCode);
  wasm->wasm()->setFailStateForTesting(proxy_wasm::FailState::StartFailed);
  EXPECT_EQ(toWasmEvent(wasm_base), WasmEvent::StartFailed);
  wasm->wasm()->setFailStateForTesting(proxy_wasm::FailState::ConfigureFailed);
  EXPECT_EQ(toWasmEvent(wasm_base), WasmEvent::ConfigureFailed);
  wasm->wasm()->setFailStateForTesting(proxy_wasm::FailState::RuntimeError);
  EXPECT_EQ(toWasmEvent(wasm_base), WasmEvent::RuntimeError);

  uint32_t grpc_call_token1 = wasm->wasm()->nextGrpcCallId();
  EXPECT_TRUE(wasm->wasm()->isGrpcCallId(grpc_call_token1));
  uint32_t grpc_call_token2 = wasm->wasm()->nextGrpcCallId();
  EXPECT_TRUE(wasm->wasm()->isGrpcCallId(grpc_call_token2));
  EXPECT_NE(grpc_call_token1, grpc_call_token2);

  uint32_t grpc_stream_token1 = wasm->wasm()->nextGrpcStreamId();
  EXPECT_TRUE(wasm->wasm()->isGrpcStreamId(grpc_stream_token1));
  uint32_t grpc_stream_token2 = wasm->wasm()->nextGrpcStreamId();
  EXPECT_TRUE(wasm->wasm()->isGrpcStreamId(grpc_stream_token2));
  EXPECT_NE(grpc_stream_token1, grpc_stream_token2);

  uint32_t http_call_token1 = wasm->wasm()->nextHttpCallId();
  EXPECT_TRUE(wasm->wasm()->isHttpCallId(http_call_token1));
  uint32_t http_call_token2 = wasm->wasm()->nextHttpCallId();
  EXPECT_TRUE(wasm->wasm()->isHttpCallId(http_call_token2));
  EXPECT_NE(http_call_token1, http_call_token2);

  auto root_context = static_cast<Context*>(wasm->wasm()->createRootContext(plugin));
  EXPECT_EQ(root_context->getBuffer(WasmBufferType::HttpCallResponseBody), nullptr);
  EXPECT_EQ(root_context->getBuffer(WasmBufferType::PluginConfiguration), nullptr);
  delete root_context;

  Filters::Common::Expr::CelStatePrototype wasm_state_prototype(
      true, Filters::Common::Expr::CelStateType::Bytes, "",
      StreamInfo::FilterState::LifeSpan::FilterChain);
  auto wasm_state = std::make_unique<Filters::Common::Expr::CelState>(wasm_state_prototype);
  Protobuf::Arena arena;
  EXPECT_EQ(wasm_state->exprValue(&arena, true).type(),
            Filters::Common::Expr::CelValue::Type::kNullType);
  wasm_state->setValue("foo");
  auto any = wasm_state->serializeAsProto();
  EXPECT_TRUE(static_cast<Protobuf::Any*>(any.get())->Is<Protobuf::BytesValue>());
}

TEST_P(WasmCommonTest, Logging) {
  auto vm_configuration = "logging";
  auto plugin_configuration = "configure-test";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);
  plugin_config.mutable_configuration()->set_value(plugin_configuration);

  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);

  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  auto wasm = std::make_shared<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_NE(wasm, nullptr);
  EXPECT_NE(wasm->buildVersion(), "");
  EXPECT_NE(std::unique_ptr<ContextBase>(wasm->createContext(plugin)), nullptr);
  wasm->setCreateContextForTesting(
      [](Wasm*, const std::shared_ptr<Plugin>&) -> ContextBase* { return nullptr; },
      [](Wasm*, const std::shared_ptr<Plugin>&) -> ContextBase* { return nullptr; });
  EXPECT_EQ(std::unique_ptr<ContextBase>(wasm->createContext(plugin)), nullptr);
  auto wasm_weak = std::weak_ptr<Extensions::Common::Wasm::Wasm>(wasm);
  auto wasm_handle = std::make_shared<Extensions::Common::Wasm::WasmHandle>(std::move(wasm));
  EXPECT_TRUE(wasm_weak.lock()->load(code, true));
  EXPECT_TRUE(wasm_weak.lock()->initialize());
  auto thread_local_wasm = std::make_shared<Wasm>(wasm_handle, *dispatcher_);
  thread_local_wasm.reset();

  auto wasm_lock = wasm_weak.lock();
  wasm_lock->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::info, Eq("on_configuration configure-test")));
        EXPECT_CALL(*root_context, log_(spdlog::level::trace, Eq("test trace logging")));
        EXPECT_CALL(*root_context, log_(spdlog::level::debug, Eq("test debug logging")));
        EXPECT_CALL(*root_context, log_(spdlog::level::warn, Eq("test warn logging")));
        EXPECT_CALL(*root_context, log_(spdlog::level::err, Eq("test error logging")));
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("log level is 1")));
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_done logging")));
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_delete logging")));
        return root_context;
      });

  auto root_context = static_cast<TestContext*>(wasm_weak.lock()->start(plugin));
  EXPECT_EQ(root_context->getConfiguration(), "logging");
  if (std::get<0>(GetParam()) != "null") {
    EXPECT_TRUE(root_context->validateConfiguration("", plugin));
  }
  wasm_weak.lock()->configure(root_context, plugin);
  EXPECT_EQ(root_context->getStatus().first, 0);

  wasm_handle.reset();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  // This will fault on nullptr if wasm has been deleted.
  wasm_weak.lock()->setTimerPeriod(root_context->id(), std::chrono::milliseconds(10));
  wasm_weak.lock()->tickHandler(root_context->id());
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher_->clearDeferredDeleteList();
}

TEST_P(WasmCommonTest, BadSignature) {
  if (std::get<0>(GetParam()) != "v8") {
    return;
  }
  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/bad_signature_cpp.wasm"));
  EXPECT_FALSE(code.empty());

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", "", code);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  // Deliberately load the non-precompiled bad-signature module from source.
  EXPECT_TRUE(wasm->load(code, false));
  EXPECT_FALSE(wasm->initialize());
  EXPECT_TRUE(wasm->isFailed());
  EXPECT_EQ(wasm->fail_state(), proxy_wasm::FailState::UnableToInitializeCode);

  // A VM that fails to initialize has not crashed.
  auto crashed = TestUtility::findCounter(stats_store_, "wasm.wasm.envoy.wasm.runtime.v8.crashed");
  ASSERT_NE(nullptr, crashed);
  EXPECT_EQ(0, crashed->value());
}

TEST_P(WasmCommonTest, Segv) {
#if defined(__has_feature)
#if __has_feature(undefined_behavior_sanitizer)
  GTEST_SKIP() << "This test is not expected to work with UBSAN.";
#endif
#endif
  if (std::get<0>(GetParam()) != "v8") {
    return;
  }
  auto vm_configuration = "segv";
  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm"));
  EXPECT_FALSE(code.empty());

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  TestContext* root_context = nullptr;
  wasm->setCreateContextForTesting(
      nullptr, [&root_context](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::err, Eq("before badptr")));
        return root_context;
      });
  wasm->start(plugin);
  EXPECT_TRUE(wasm->isFailed());

  // Subsequent calls should be NOOP(s).

  root_context->onResolveDns(0, Envoy::Network::DnsResolver::ResolutionStatus::Completed, {});
  Envoy::Stats::MockMetricSnapshot stats_snapshot;
  root_context->onStatsUpdate(stats_snapshot);
}

// The crashed counter counts a VM that fails with a runtime error once.
TEST_P(WasmCommonTest, CrashedCounter) {
#if defined(__has_feature)
#if __has_feature(undefined_behavior_sanitizer)
  GTEST_SKIP() << "This test is not expected to work with UBSAN.";
#endif
#endif
  if (std::get<0>(GetParam()) != "v8") {
    return;
  }
  auto vm_configuration = "segv";
  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm"));
  EXPECT_FALSE(code.empty());

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);
  auto crashed = TestUtility::findCounter(stats_store_, "wasm.wasm.envoy.wasm.runtime.v8.crashed");
  ASSERT_NE(nullptr, crashed);

  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  EXPECT_EQ(0, crashed->value());

  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::err, Eq("before badptr")));
        return root_context;
      });
  wasm->start(plugin);
  EXPECT_TRUE(wasm->isFailed());
  EXPECT_EQ(1, crashed->value());

  // Another runtime error in the same VM is not counted again.
  wasm->wasm_vm()->fail(proxy_wasm::FailState::RuntimeError, "another runtime error");
  EXPECT_EQ(1, crashed->value());
}

TEST_P(WasmCommonTest, DivByZero) {
#if defined(__has_feature)
#if __has_feature(undefined_behavior_sanitizer)
  GTEST_SKIP() << "This test is not expected to work with UBSAN.";
#endif
#endif
  if (std::get<0>(GetParam()) != "v8") {
    return;
  }
  auto vm_configuration = "divbyzero";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_NE(wasm, nullptr);
  auto context = std::make_unique<TestContext>(wasm.get());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::err, Eq("before div by zero")));
        // Division by zero may yield a value with more recent versions of Emscripten
        EXPECT_CALL(*root_context, log_(spdlog::level::err, HasSubstr("divide by zero:")))
            .Times(AtMost(1));
        return root_context;
      });
  wasm->start(plugin);
}

TEST_P(WasmCommonTest, IntrinsicGlobals) {
  auto vm_configuration = "globals";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  EXPECT_NE(wasm, nullptr);
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::warn, Eq("NaN nan")));
        EXPECT_CALL(*root_context, log_(spdlog::level::warn, Eq("inf inf"))).Times(3);
        return root_context;
      });
  wasm->start(plugin);
}

TEST_P(WasmCommonTest, Utilities) {
  auto vm_configuration = "utilities";
  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  EXPECT_NE(wasm, nullptr);
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_vm_start utilities")));
        return root_context;
      });
  wasm->start(plugin);

  // Context
  auto context = std::make_unique<Context>();
  context->error("error");

  // Buffer
  Extensions::Common::Wasm::Buffer buffer;
  Extensions::Common::Wasm::Buffer const_buffer;
  Extensions::Common::Wasm::Buffer string_buffer;
  auto buffer_impl = std::make_unique<Envoy::Buffer::OwnedImpl>("contents");
  buffer.set(buffer_impl.get());
  const_buffer.set(static_cast<const ::Envoy::Buffer::Instance*>(buffer_impl.get()));
  string_buffer.set("contents");
  std::string data("contents");
  if (std::get<0>(GetParam()) != "null") {
    EXPECT_EQ(WasmResult::InvalidMemoryAccess,
              buffer.copyTo(wasm.get(), 0, 1 << 30 /* length too long */, 0, 0));
    EXPECT_EQ(WasmResult::InvalidMemoryAccess,
              buffer.copyTo(wasm.get(), 0, 1, 1 << 30 /* bad pointer location */, 0));
    EXPECT_EQ(WasmResult::InvalidMemoryAccess,
              buffer.copyTo(wasm.get(), 0, 1, 0, 1 << 30 /* bad size location */));
    EXPECT_EQ(WasmResult::BadArgument, buffer.copyFrom(1, 1, data));
    EXPECT_EQ(WasmResult::BadArgument, const_buffer.copyFrom(1, 1, data));
    EXPECT_EQ(WasmResult::BadArgument, string_buffer.copyFrom(1, 1, data));
  }
}

TEST_P(WasmCommonTest, Stats) {
  // We set logger level to critical here to gain more coverage.
  Logger::Registry::getLog(Logger::Id::wasm).set_level(spdlog::level::critical);

  auto vm_configuration = "stats";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  EXPECT_NE(wasm, nullptr);
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::trace, Eq("get counter = 1")));
        EXPECT_CALL(*root_context, log_(spdlog::level::debug, Eq("get counter = 2")));
        // recordMetric on a Counter is the same as increment.
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("get counter = 5")));
        EXPECT_CALL(*root_context, log_(spdlog::level::warn, Eq("get gauge = 2")));
        // Get is not supported on histograms.
        EXPECT_CALL(*root_context, log_(spdlog::level::err, Eq("get histogram = Unsupported")));
        return root_context;
      });
  wasm->start(plugin);
}

// The wasm_vm_count gauge is process-wide, updated once per Wasm VM instance regardless of the
// runtime or the scope/prefix the plugin config uses.
TEST_P(WasmCommonTest, WasmVmCountGauge) {
  auto vm_configuration = "vm_count_gauge";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);

  EXPECT_EQ(nullptr, TestUtility::findGauge(stats_store_, "wasm.wasm_vm_count"));

  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_NE(wasm, nullptr);
  auto gauge = TestUtility::findGauge(stats_store_, "wasm.wasm_vm_count");
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(1, gauge->value());

  wasm.reset();
  EXPECT_EQ(0, gauge->value());
}

// The memory_size gauge adds up the linear memory of every VM instance of a runtime and drops the
// VM's share when the VM is destroyed.
TEST_P(WasmCommonTest, MemorySizeGauge) {
  auto vm_configuration = "memory_size_gauge";
  const std::string runtime = absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() = runtime;
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);

  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_NE(wasm, nullptr);
  auto gauge =
      TestUtility::findGauge(stats_store_, absl::StrCat("wasm.wasm.", runtime, ".memory_size"));
  ASSERT_NE(nullptr, gauge);
  EXPECT_EQ(0, gauge->value());

  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->updateMemoryStats();
  if (std::get<0>(GetParam()) == "null") {
    // The Null VM has no linear memory and is never accounted.
    EXPECT_EQ(0, gauge->value());
    return;
  }
  const uint64_t size = wasm->wasm_vm()->getMemorySize();
  EXPECT_GT(size, 0U);
  EXPECT_EQ(size, gauge->value());

  // A second VM of the same runtime adds its own share.
  auto wasm2 = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_TRUE(wasm2->load(code, true));
  EXPECT_TRUE(wasm2->initialize());
  wasm2->updateMemoryStats();
  const uint64_t size2 = wasm2->wasm_vm()->getMemorySize();
  EXPECT_GT(size2, 0U);
  EXPECT_EQ(size + size2, gauge->value());

  // A failed VM is no longer sampled but keeps its share until it is destroyed.
  wasm2->setFailStateForTesting(proxy_wasm::FailState::RuntimeError);
  wasm2->updateMemoryStats();
  EXPECT_EQ(size + size2, gauge->value());

  wasm2.reset();
  EXPECT_EQ(size, gauge->value());
  wasm.reset();
  EXPECT_EQ(0, gauge->value());
}

// The memory_size gauge is updated when a base VM is created and when a thread-local plugin is
// created on a cloned VM.
TEST_P(WasmCommonTest, MemorySizeGaugeThreadLocalPlugin) {
  NiceMock<Init::MockManager> init_manager;
  auto vm_configuration = "memory_size_gauge";
  const std::string runtime = absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto vm_config = plugin_config.mutable_vm_config();
  vm_config->set_runtime(runtime);
  vm_config->set_allow_precompiled(true);
  Protobuf::StringValue vm_configuration_string;
  vm_configuration_string.set_value(vm_configuration);
  std::ignore = vm_config->mutable_configuration()->PackFrom(vm_configuration_string);
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  vm_config->mutable_code()->mutable_local()->set_inline_bytes(code);
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);

  WasmHandleSharedPtr wasm_handle;
  createWasm(plugin, scope_, cluster_manager_, init_manager, *dispatcher_, *api_,
             lifecycle_notifier_, remote_data_provider_,
             [&wasm_handle](const WasmHandleSharedPtr& w) { wasm_handle = w; });
  ASSERT_NE(wasm_handle, nullptr);
  auto gauge =
      TestUtility::findGauge(stats_store_, absl::StrCat("wasm.wasm.", runtime, ".memory_size"));
  ASSERT_NE(nullptr, gauge);
  const uint64_t base_size =
      std::get<0>(GetParam()) == "null" ? 0 : wasm_handle->wasm()->wasm_vm()->getMemorySize();
  EXPECT_EQ(base_size, gauge->value());

  auto plugin_handle = getOrCreateThreadLocalPlugin(wasm_handle, plugin, *dispatcher_);
  ASSERT_NE(plugin_handle, nullptr);
  ASSERT_NE(plugin_handle->wasmHandle(), nullptr);
  EXPECT_NE(plugin_handle->wasmHandle(), wasm_handle);
  const uint64_t local_size = std::get<0>(GetParam()) == "null"
                                  ? 0
                                  : plugin_handle->wasmHandle()->wasm()->wasm_vm()->getMemorySize();
  EXPECT_EQ(base_size + local_size, gauge->value());

  plugin_handle.reset();
  wasm_handle.reset();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher_->clearDeferredDeleteList();
  proxy_wasm::clearWasmCachesForTesting();
  EXPECT_EQ(0, gauge->value());
}

TEST_P(WasmCommonTest, Foreign) {
  auto vm_configuration = "foreign";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), "", scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_NE(wasm, nullptr);
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        // Use regex matchers because `zlib` and `zlib-ng` produce slightly different
        // compressed sizes (23 vs 24 bytes) due to different optimization strategies.
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::trace, MatchesRegex("compress 2000 -> 2[0-9]")));
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::debug, MatchesRegex("uncompress 2[0-9] -> 2000")));
        return root_context;
      });
  wasm->start(plugin);
}

TEST_P(WasmCommonTest, GenericSecret) {
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context;
  for (const std::string yaml : {R"EOF(
name: api-key
generic_secret:
  secret:
    inline_string: "s3cr3t"
)EOF",
                                 R"EOF(
name: credentials
generic_secret:
  secrets:
    client_id:
      inline_string: "id"
)EOF"}) {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    TestUtility::loadFromYaml(yaml, secret);
    ASSERT_OK(server_context.secretManager().addStaticSecret(secret));
  }

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  TestUtility::loadFromYaml(R"EOF(
generic_secrets:
  api_key:
    name: api-key
  oauth:
    name: credentials
)EOF",
                            plugin_config);
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value("generic_secret");

  auto secrets = GenericSecrets::create(plugin_config, server_context, std::nullopt);
  ASSERT_OK(secrets);
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_,
                                                                   std::move(secrets.value()));
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), "", scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_NE(wasm, nullptr);
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("secret api_key = s3cr3t")));
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("secret oauth.client_id = id")));
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("secret undeclared not found")));
        return root_context;
      });
  wasm->start(plugin);
}

TEST_P(WasmCommonTest, OnForeign) {
  auto vm_configuration = "on_foreign";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities;
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), "", scope_, *api_, cluster_manager_, *dispatcher_);
  EXPECT_NE(wasm, nullptr);
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  TestContext* test_context = nullptr;
  wasm->setCreateContextForTesting(
      nullptr, [&test_context](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto context = new TestContext(wasm, plugin);
        EXPECT_CALL(*context, log_(spdlog::level::debug, Eq("on_foreign start")));
        EXPECT_CALL(*context, log_(spdlog::level::info, Eq("on_foreign_function 7 13")));
        test_context = context;
        return context;
      });
  wasm->start(plugin);
  test_context->onForeignFunction(7, 13);
}

TEST_P(WasmCommonTest, WASI) {
  if (std::get<0>(GetParam()) == "null") {
    // This test has no meaning unless it is invoked by actual Wasm code
    return;
  }
  auto vm_configuration = "WASI";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), "", scope_, *api_, cluster_manager_, *dispatcher_);

  EXPECT_NE(wasm, nullptr);
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("WASI write to stdout")));
        EXPECT_CALL(*root_context, log_(spdlog::level::err, Eq("WASI write to stderr")));
        return root_context;
      });
  wasm->start(plugin);
}

TEST_P(WasmCommonTest, VmCache) {
  NiceMock<Init::MockManager> init_manager;
  auto vm_configuration = "vm_cache";
  auto plugin_configuration = "done";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);
  plugin_config.mutable_configuration()->set_value(plugin_configuration);

  auto vm_config = plugin_config.mutable_vm_config();
  vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
  vm_config->set_allow_precompiled(true);
  Protobuf::StringValue vm_configuration_string;
  vm_configuration_string.set_value(vm_configuration);
  std::ignore = vm_config->mutable_configuration()->PackFrom(vm_configuration_string);
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
        absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestCpp";
  }
  EXPECT_FALSE(code.empty());
  vm_config->mutable_code()->mutable_local()->set_inline_bytes(code);
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);

  WasmHandleSharedPtr wasm_handle;
  createWasm(plugin, scope_, cluster_manager_, init_manager, *dispatcher_, *api_,
             lifecycle_notifier_, remote_data_provider_,
             [&wasm_handle](const WasmHandleSharedPtr& w) { wasm_handle = w; });
  EXPECT_NE(wasm_handle, nullptr);

  WasmHandleSharedPtr wasm_handle2;
  createWasm(plugin, scope_, cluster_manager_, init_manager, *dispatcher_, *api_,
             lifecycle_notifier_, remote_data_provider_,
             [&wasm_handle2](const WasmHandleSharedPtr& w) { wasm_handle2 = w; });
  EXPECT_NE(wasm_handle2, nullptr);
  EXPECT_EQ(wasm_handle, wasm_handle2);

  auto plugin_handle_local = getOrCreateThreadLocalPlugin(
      wasm_handle, plugin,
      [&](const WasmHandleBaseSharedPtr& base_wasm) -> WasmHandleBaseSharedPtr {
        auto wasm =
            std::make_shared<Wasm>(std::static_pointer_cast<WasmHandle>(base_wasm), *dispatcher_);
        wasm->setCreateContextForTesting(
            nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
              auto root_context = new TestContext(wasm, plugin);
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_vm_start vm_cache")));
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_done logging")));
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_delete logging")));
              return root_context;
            });
        return std::make_shared<WasmHandle>(wasm);
      },
      [](const WasmHandleBaseSharedPtr& wasm_handle,
         const PluginBaseSharedPtr& plugin) -> PluginHandleBaseSharedPtr {
        return std::make_shared<PluginHandle>(std::static_pointer_cast<WasmHandle>(wasm_handle),
                                              std::static_pointer_cast<Plugin>(plugin));
      });
  wasm_handle.reset();
  wasm_handle2.reset();

  auto wasm = plugin_handle_local->wasm();
  plugin_handle_local.reset();

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  wasm->configure(wasm->getContext(1), plugin);
  plugin.reset();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher_->clearDeferredDeleteList();

  proxy_wasm::clearWasmCachesForTesting();
}

// Changing environment variables must produce a distinct VM, not a cache hit.
TEST_P(WasmCommonTest, VmCacheEnvVarChange) {
  // NullVm doesn't support key_values environment variables.
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  NiceMock<Init::MockManager> init_manager;

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto* vm_config = plugin_config.mutable_vm_config();
  vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
  vm_config->set_allow_precompiled(true);
  const std::string code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  vm_config->mutable_code()->mutable_local()->set_inline_bytes(code);

  auto plugin1 = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  WasmHandleSharedPtr wasm_handle1;
  createWasm(plugin1, scope_, cluster_manager_, init_manager, *dispatcher_, *api_,
             lifecycle_notifier_, remote_data_provider_,
             [&wasm_handle1](const WasmHandleSharedPtr& w) { wasm_handle1 = w; });
  EXPECT_NE(wasm_handle1, nullptr);

  // Same config but with an env var added — must produce a new VM, not a cache hit.
  (*vm_config->mutable_environment_variables()->mutable_key_values())["K"] = "V";
  auto plugin2 = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  WasmHandleSharedPtr wasm_handle2;
  createWasm(plugin2, scope_, cluster_manager_, init_manager, *dispatcher_, *api_,
             lifecycle_notifier_, remote_data_provider_,
             [&wasm_handle2](const WasmHandleSharedPtr& w) { wasm_handle2 = w; });
  EXPECT_NE(wasm_handle2, nullptr);
  EXPECT_NE(wasm_handle1, wasm_handle2);

  proxy_wasm::clearWasmCachesForTesting();
}

// The fields of `vm_config` the VM is built from are part of the VM identity: plugins differing in
// any of them must not share a VM, because the VM is created and configured by whichever plugin
// creates it first. The fields that only govern how the code is loaded are not.
TEST_P(WasmCommonTest, VmCacheVmConfigChange) {
  // NullVm has no separate VM configuration to vary.
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  NiceMock<Init::MockManager> init_manager;

  const std::string code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm"));
  EXPECT_FALSE(code.empty());

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  // Keep the base source-loaded so the allow_precompiled variant below proves the flag does not
  // split the VM cache.
  auto* base_vm_config = plugin_config.mutable_vm_config();
  base_vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
  base_vm_config->mutable_code()->mutable_local()->set_inline_bytes(code);

  auto create = [&](const envoy::extensions::wasm::v3::PluginConfig& config) {
    auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(config, local_info_);
    WasmHandleSharedPtr wasm_handle;
    createWasm(plugin, scope_, cluster_manager_, init_manager, *dispatcher_, *api_,
               lifecycle_notifier_, remote_data_provider_,
               [&wasm_handle](const WasmHandleSharedPtr& w) { wasm_handle = w; });
    return wasm_handle;
  };

  // Held for the whole test: the base Wasm cache keeps only a weak reference to it.
  auto base_handle = create(plugin_config);
  EXPECT_NE(base_handle, nullptr);
  EXPECT_EQ(create(plugin_config), base_handle);

  // `allow_precompiled` and `nack_on_code_cache_miss` govern how the code is loaded and fetched,
  // not what the VM ends up being, so they must not split the VM cache.
  {
    auto config = plugin_config;
    config.mutable_vm_config()->set_allow_precompiled(true);
    EXPECT_EQ(create(config), base_handle);
  }
  {
    auto config = plugin_config;
    config.mutable_vm_config()->set_nack_on_code_cache_miss(true);
    EXPECT_EQ(create(config), base_handle);
  }

  // Capability restrictions are applied when the VM is created, so a restricted plugin must never
  // end up on the unrestricted VM. Only distinctness is asserted: whether the restricted VM starts
  // depends on which capabilities the test module needs, but a VM key that ignored the restrictions
  // would have returned `base_handle` itself.
  {
    auto config = plugin_config;
    config.mutable_vm_config()->set_allow_precompiled(true);
    config.mutable_vm_config()
        ->mutable_capability_restriction_config()
        ->mutable_allowed_capabilities()
        ->insert({"proxy_log", envoy::extensions::wasm::v3::SanitizationConfig()});
    EXPECT_NE(create(config), base_handle);
  }
  proxy_wasm::clearWasmCachesForTesting();
}

// The deprecated plugin level capability restrictions are normalized onto the VM configuration, so
// they must be covered by the VM key just like the VM level ones. As above, only distinctness from
// the unrestricted VM is asserted.
TEST_P(WasmCommonTest, DEPRECATED_FEATURE_TEST(VmCacheDeprecatedCapabilityRestriction)) {
  // NullVm has no separate VM configuration to vary.
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  NiceMock<Init::MockManager> init_manager;

  const std::string code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm"));
  EXPECT_FALSE(code.empty());

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto* base_vm_config = plugin_config.mutable_vm_config();
  base_vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
  base_vm_config->set_allow_precompiled(true);
  base_vm_config->mutable_code()->mutable_local()->set_inline_bytes(code);

  auto create = [&](const envoy::extensions::wasm::v3::PluginConfig& config) {
    auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(config, local_info_);
    WasmHandleSharedPtr wasm_handle;
    createWasm(plugin, scope_, cluster_manager_, init_manager, *dispatcher_, *api_,
               lifecycle_notifier_, remote_data_provider_,
               [&wasm_handle](const WasmHandleSharedPtr& w) { wasm_handle = w; });
    return wasm_handle;
  };

  // Held for the whole test: the base Wasm cache keeps only a weak reference to it.
  auto base_handle = create(plugin_config);
  EXPECT_NE(base_handle, nullptr);

  auto config = plugin_config;
  config.mutable_capability_restriction_config()->mutable_allowed_capabilities()->insert(
      {"proxy_log", envoy::extensions::wasm::v3::SanitizationConfig()});
  EXPECT_NE(create(config), base_handle);

  proxy_wasm::clearWasmCachesForTesting();
}

TEST_P(WasmCommonTest, RemoteCode) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Init::MockManager> init_manager;
  Init::ExpectableWatcherImpl init_watcher;
  auto vm_configuration = "vm_cache";
  auto plugin_configuration = "done";

  std::string code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));

  Extensions::Common::Wasm::PluginSharedPtr plugin;
  {
    // plugin_config is only valid in this scope.
    // test that the proto_config parameter is released after the factory is created
    envoy::extensions::wasm::v3::PluginConfig plugin_config;
    *plugin_config.mutable_vm_config()->mutable_runtime() =
        absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
    plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);
    plugin_config.mutable_configuration()->set_value(plugin_configuration);

    auto vm_config = plugin_config.mutable_vm_config();
    vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
    vm_config->set_allow_precompiled(true);
    Protobuf::BytesValue vm_configuration_bytes;
    vm_configuration_bytes.set_value(vm_configuration);
    std::ignore = vm_config->mutable_configuration()->PackFrom(vm_configuration_bytes);
    std::string sha256 = Extensions::Common::Wasm::sha256(code);
    std::string sha256Hex = Hex::encode(absl::Span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(&*sha256.begin()), sha256.size()));
    vm_config->mutable_code()->mutable_remote()->set_sha256(sha256Hex);
    vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_uri(
        "http://example.com/test.wasm");
    vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_cluster("example_com");
    vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->mutable_timeout()->set_seconds(
        5);

    plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  }

  WasmHandleSharedPtr wasm_handle;
  NiceMock<Http::MockAsyncClient> client;
  NiceMock<Http::MockAsyncClientRequest> request(&client);

  cluster_manager.initializeThreadLocalClusters({"example_com"});
  EXPECT_CALL(cluster_manager.thread_local_cluster_, httpAsyncClient())
      .WillOnce(ReturnRef(cluster_manager.thread_local_cluster_.async_client_));
  EXPECT_CALL(cluster_manager.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(
            Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}));
        response->body().add(code);
        callbacks.onSuccess(request, std::move(response));
        return nullptr;
      });

  Init::TargetHandlePtr init_target_handle;
  EXPECT_CALL(init_manager, add(_)).WillOnce([&](const Init::Target& target) {
    init_target_handle = target.createHandle("test");
  });
  createWasm(plugin, scope_, cluster_manager, init_manager, *dispatcher_, *api_,
             lifecycle_notifier_, remote_data_provider_,
             [&wasm_handle](const WasmHandleSharedPtr& w) { wasm_handle = w; });

  EXPECT_CALL(init_watcher, ready());
  init_target_handle->initialize(init_watcher);

  EXPECT_NE(wasm_handle, nullptr);

  auto plugin_handle_local = getOrCreateThreadLocalPlugin(
      wasm_handle, plugin,
      [&](const WasmHandleBaseSharedPtr& base_wasm) -> WasmHandleBaseSharedPtr {
        auto wasm =
            std::make_shared<Wasm>(std::static_pointer_cast<WasmHandle>(base_wasm), *dispatcher_);
        wasm->setCreateContextForTesting(
            nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
              auto root_context = new TestContext(wasm, plugin);
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_vm_start vm_cache")));
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_done logging")));
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_delete logging")));
              return root_context;
            });
        return std::make_shared<WasmHandle>(wasm);
      },
      [](const WasmHandleBaseSharedPtr& wasm_handle,
         const PluginBaseSharedPtr& plugin) -> PluginHandleBaseSharedPtr {
        return std::make_shared<PluginHandle>(std::static_pointer_cast<WasmHandle>(wasm_handle),
                                              std::static_pointer_cast<Plugin>(plugin));
      });
  wasm_handle.reset();

  auto wasm = plugin_handle_local->wasm();
  plugin_handle_local.reset();

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  wasm->configure(wasm->getContext(1), plugin);
  plugin.reset();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher_->clearDeferredDeleteList();
}

TEST_P(WasmCommonTest, RemoteCodeMultipleRetry) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Init::MockManager> init_manager;
  Init::ExpectableWatcherImpl init_watcher;
  auto vm_configuration = "vm_cache";
  auto plugin_configuration = "done";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);
  plugin_config.mutable_configuration()->set_value(plugin_configuration);

  std::string code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));

  auto vm_config = plugin_config.mutable_vm_config();
  vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
  vm_config->set_allow_precompiled(true);
  Protobuf::StringValue vm_configuration_string;
  vm_configuration_string.set_value(vm_configuration);
  std::ignore = vm_config->mutable_configuration()->PackFrom(vm_configuration_string);
  std::string sha256 = Extensions::Common::Wasm::sha256(code);
  std::string sha256Hex = Hex::encode(
      absl::Span<const uint8_t>(reinterpret_cast<const uint8_t*>(&*sha256.begin()), sha256.size()));
  int num_retries = 3;
  vm_config->mutable_code()->mutable_remote()->set_sha256(sha256Hex);
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_uri(
      "http://example.com/test.wasm");
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_cluster("example_com");
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->mutable_timeout()->set_seconds(
      5);
  vm_config->mutable_code()
      ->mutable_remote()
      ->mutable_retry_policy()
      ->mutable_num_retries()
      ->set_value(num_retries);
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);

  WasmHandleSharedPtr wasm_handle;
  NiceMock<Http::MockAsyncClient> client;
  NiceMock<Http::MockAsyncClientRequest> request(&client);

  cluster_manager.initializeThreadLocalClusters({"example_com"});
  EXPECT_CALL(cluster_manager.thread_local_cluster_, httpAsyncClient())
      .WillRepeatedly(ReturnRef(cluster_manager.thread_local_cluster_.async_client_));
  EXPECT_CALL(cluster_manager.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&, retry = num_retries](Http::RequestMessagePtr&,
                                               Http::AsyncClient::Callbacks& callbacks,
                                               const Http::AsyncClient::RequestOptions&) mutable
                          -> Http::AsyncClient::Request* {
        if (retry-- == 0) {
          Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(
              Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "503"}}}));
          callbacks.onSuccess(request, std::move(response));
          return nullptr;
        } else {
          Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(
              Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}));
          response->body().add(code);
          callbacks.onSuccess(request, std::move(response));
          return nullptr;
        }
      });

  Init::TargetHandlePtr init_target_handle;
  EXPECT_CALL(init_manager, add(_)).WillOnce([&](const Init::Target& target) {
    init_target_handle = target.createHandle("test");
  });
  createWasm(plugin, scope_, cluster_manager, init_manager, *dispatcher_, *api_,
             lifecycle_notifier_, remote_data_provider_,
             [&wasm_handle](const WasmHandleSharedPtr& w) { wasm_handle = w; });

  EXPECT_CALL(init_watcher, ready());
  init_target_handle->initialize(init_watcher);

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_NE(wasm_handle, nullptr);

  auto plugin_handle_local = getOrCreateThreadLocalPlugin(
      wasm_handle, plugin,
      [&](const WasmHandleBaseSharedPtr& base_wasm) -> WasmHandleBaseSharedPtr {
        auto wasm =
            std::make_shared<Wasm>(std::static_pointer_cast<WasmHandle>(base_wasm), *dispatcher_);
        wasm->setCreateContextForTesting(
            nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
              auto root_context = new TestContext(wasm, plugin);
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_vm_start vm_cache")));
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_done logging")));
              EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("on_delete logging")));
              return root_context;
            });
        return std::make_shared<WasmHandle>(wasm);
      },
      [](const WasmHandleBaseSharedPtr& wasm_handle,
         const PluginBaseSharedPtr& plugin) -> PluginHandleBaseSharedPtr {
        return std::make_shared<PluginHandle>(std::static_pointer_cast<WasmHandle>(wasm_handle),
                                              std::static_pointer_cast<Plugin>(plugin));
      });
  wasm_handle.reset();

  auto wasm = plugin_handle_local->wasm();
  plugin_handle_local.reset();

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  wasm->configure(wasm->getContext(1), plugin);
  plugin.reset();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher_->clearDeferredDeleteList();
}

// A second createWasm for the same remote code while a fetch is in progress must not fail the
// config: it fetches the code itself, and a failure of that fetch must not overwrite code that a
// concurrent fetch has already cached.
TEST_P(WasmCommonTest, RemoteCodeInProgressRace) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Init::MockManager> init_manager;
  Init::ExpectableWatcherImpl init_watcher;

  std::string code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      absl::StrCat("{{ test_rundir }}/test/extensions/common/wasm/test_data/test_cpp.wasm")));

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto vm_config = plugin_config.mutable_vm_config();
  vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
  vm_config->set_allow_precompiled(true);
  Protobuf::BytesValue vm_configuration_bytes;
  vm_configuration_bytes.set_value("vm_cache");
  std::ignore = vm_config->mutable_configuration()->PackFrom(vm_configuration_bytes);
  plugin_config.mutable_configuration()->set_value("done");

  std::string sha256_str = Extensions::Common::Wasm::sha256(code);
  std::string sha256Hex = Hex::encode(absl::Span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(&*sha256_str.begin()), sha256_str.size()));
  vm_config->mutable_code()->mutable_remote()->set_sha256(sha256Hex);
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_uri(
      "http://example.com/test.wasm");
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_cluster("example_com");
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->mutable_timeout()->set_seconds(
      5);
  vm_config->mutable_code()
      ->mutable_remote()
      ->mutable_retry_policy()
      ->mutable_num_retries()
      ->set_value(0);

  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);

  NiceMock<Http::MockAsyncClient> client;
  NiceMock<Http::MockAsyncClientRequest> request(&client);

  // The first fetch succeeds, every later one fails.
  int http_fetch_count = 0;
  cluster_manager.initializeThreadLocalClusters({"example_com"});
  EXPECT_CALL(cluster_manager.thread_local_cluster_, httpAsyncClient())
      .WillRepeatedly(ReturnRef(cluster_manager.thread_local_cluster_.async_client_));
  EXPECT_CALL(cluster_manager.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const bool success = http_fetch_count++ == 0;
        Http::ResponseMessagePtr response(new Http::ResponseMessageImpl(Http::ResponseHeaderMapPtr{
            new Http::TestResponseHeaderMapImpl{{":status", success ? "200" : "503"}}}));
        if (success) {
          response->body().add(code);
        }
        callbacks.onSuccess(request, std::move(response));
        return nullptr;
      });

  std::vector<Init::TargetHandlePtr> init_target_handles;
  EXPECT_CALL(init_manager, add(_)).Times(2).WillRepeatedly([&](const Init::Target& target) {
    init_target_handles.push_back(target.createHandle("test"));
  });

  // First createWasm: cache miss, the fetch is deferred until init.
  WasmHandleSharedPtr first_handle;
  RemoteAsyncDataProviderPtr first_provider;
  EXPECT_TRUE(createWasm(plugin, scope_, cluster_manager, init_manager, *dispatcher_, *api_,
                         lifecycle_notifier_, first_provider,
                         [&first_handle](const WasmHandleSharedPtr& w) { first_handle = w; }));

  // Second createWasm with the same sha256 while the first fetch is in progress.
  int second_cb_count = 0;
  WasmHandleSharedPtr second_handle;
  RemoteAsyncDataProviderPtr second_provider;
  EXPECT_TRUE(createWasm(plugin, scope_, cluster_manager, init_manager, *dispatcher_, *api_,
                         lifecycle_notifier_, second_provider, [&](const WasmHandleSharedPtr& w) {
                           ++second_cb_count;
                           second_handle = w;
                         }));
  EXPECT_EQ(second_cb_count, 0);
  EXPECT_EQ(http_fetch_count, 0);
  ASSERT_EQ(init_target_handles.size(), 2);

  // The first fetch succeeds.
  EXPECT_CALL(init_watcher, ready()).Times(2);
  init_target_handles[0]->initialize(init_watcher);
  EXPECT_NE(first_handle, nullptr);

  // The second fetch fails, but still gets the code cached by the first one.
  init_target_handles[1]->initialize(init_watcher);
  EXPECT_EQ(http_fetch_count, 2);
  EXPECT_EQ(second_cb_count, 1);
  EXPECT_NE(second_handle, nullptr);

  // The failed fetch did not poison the cache.
  WasmHandleSharedPtr third_handle;
  RemoteAsyncDataProviderPtr third_provider;
  EXPECT_TRUE(createWasm(plugin, scope_, cluster_manager, init_manager, *dispatcher_, *api_,
                         lifecycle_notifier_, third_provider,
                         [&third_handle](const WasmHandleSharedPtr& w) { third_handle = w; }));
  EXPECT_NE(third_handle, nullptr);
  EXPECT_EQ(http_fetch_count, 2);

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher_->clearDeferredDeleteList();
}

// With nack_on_code_cache_miss, a createWasm while a fetch is in progress fails immediately.
TEST_P(WasmCommonTest, RemoteCodeInProgressNackOnCacheMiss) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  NiceMock<Upstream::MockClusterManager> cluster_manager;
  NiceMock<Init::MockManager> init_manager;

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto vm_config = plugin_config.mutable_vm_config();
  vm_config->set_runtime(absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam())));
  vm_config->set_nack_on_code_cache_miss(true);
  // allow_precompiled is irrelevant because this test never loads a module.
  // A sha256 not used by any other test so that the static code cache starts empty.
  vm_config->mutable_code()->mutable_remote()->set_sha256(std::string(64, 'a'));
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_uri(
      "http://example.com/in_progress_nack.wasm");
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->set_cluster("example_com");
  vm_config->mutable_code()->mutable_remote()->mutable_http_uri()->mutable_timeout()->set_seconds(
      5);
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);

  // Keep the first fetch pending.
  NiceMock<Http::MockAsyncClient> client;
  NiceMock<Http::MockAsyncClientRequest> request(&client);
  Http::AsyncClient::Callbacks* fetch_callbacks = nullptr;
  cluster_manager.initializeThreadLocalClusters({"example_com"});
  EXPECT_CALL(cluster_manager.thread_local_cluster_, httpAsyncClient())
      .WillRepeatedly(ReturnRef(cluster_manager.thread_local_cluster_.async_client_));
  EXPECT_CALL(cluster_manager.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillOnce([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& callbacks,
                    const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        fetch_callbacks = &callbacks;
        return &request;
      });

  int cb_count = 0;
  auto cb = [&cb_count](const WasmHandleSharedPtr& w) {
    ++cb_count;
    EXPECT_EQ(w, nullptr);
  };
  EXPECT_FALSE(createWasm(plugin, scope_, cluster_manager, init_manager, *dispatcher_, *api_,
                          lifecycle_notifier_, remote_data_provider_, cb));
  EXPECT_EQ(cb_count, 1);
  EXPECT_FALSE(createWasm(plugin, scope_, cluster_manager, init_manager, *dispatcher_, *api_,
                          lifecycle_notifier_, remote_data_provider_, cb));
  EXPECT_EQ(cb_count, 2);

  // Complete the pending fetch so that it is cleaned up.
  ASSERT_NE(fetch_callbacks, nullptr);
  fetch_callbacks->onSuccess(
      request, Http::ResponseMessagePtr{new Http::ResponseMessageImpl(Http::ResponseHeaderMapPtr{
                   new Http::TestResponseHeaderMapImpl{{":status", "503"}}})});
  EXPECT_EQ(cb_count, 2);

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  dispatcher_->clearDeferredDeleteList();
}

// test that wasm imports/exports do not work when ABI restriction is enforced
TEST_P(WasmCommonTest, RestrictCapabilities) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  auto vm_configuration = "restrict_all";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_restriction_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);

  // restriction enforced if allowed_capabilities is non-empty
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities{
      {"foo", proxy_wasm::SanitizationConfig()}};
  plugin->wasmConfig().allowedCapabilities() = allowed_capabilities;
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  EXPECT_FALSE(wasm->capabilityAllowed("proxy_on_vm_start"));
  EXPECT_FALSE(wasm->capabilityAllowed("proxy_log"));
  EXPECT_FALSE(wasm->capabilityAllowed("fd_write"));

  EXPECT_NE(wasm, nullptr);
  auto context = std::make_unique<TestContext>(wasm.get());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());

  // expect no call because proxy_on_vm_start is restricted
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::info, Eq("after proxy_on_vm_start: written by proxy_log")))
            .Times(0);
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("WASI write to stdout"))).Times(0);
        return root_context;
      });
  wasm->start(plugin);
}

// test with proxy_on_vm_start allowed, but proxy_log restricted
TEST_P(WasmCommonTest, AllowOnVmStart) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  auto vm_configuration = "allow_on_vm_start";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_restriction_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities{
      {"proxy_on_vm_start", proxy_wasm::SanitizationConfig()}};
  plugin->wasmConfig().allowedCapabilities() = allowed_capabilities;
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  EXPECT_TRUE(wasm->capabilityAllowed("proxy_on_vm_start"));
  EXPECT_FALSE(wasm->capabilityAllowed("proxy_log"));
  EXPECT_FALSE(wasm->capabilityAllowed("fd_write"));

  EXPECT_NE(wasm, nullptr);
  auto context = std::make_unique<TestContext>(wasm.get());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());

  // proxy_on_vm_start will trigger proxy_log and fd_write, but expect no call because both are
  // restricted
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::info, Eq("after proxy_on_vm_start: written by proxy_log")))
            .Times(0);
        EXPECT_CALL(*root_context, log_(spdlog::level::info,
                                        Eq("after proxy_on_context_create: written by proxy_log")))
            .Times(0);
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("WASI write to stdout"))).Times(0);
        return root_context;
      });
  wasm->start(plugin);
}

// test with both proxy_on_vm_start and proxy_log allowed, but WASI restricted
TEST_P(WasmCommonTest, AllowLog) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  auto vm_configuration = "allow_log";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_restriction_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities{
      {"proxy_on_vm_start", proxy_wasm::SanitizationConfig()},
      {"proxy_log", proxy_wasm::SanitizationConfig()}};
  plugin->wasmConfig().allowedCapabilities() = allowed_capabilities;
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  // Restrict capabilities, but allow proxy_log
  EXPECT_TRUE(wasm->capabilityAllowed("proxy_on_vm_start"));
  EXPECT_TRUE(wasm->capabilityAllowed("proxy_log"));
  EXPECT_FALSE(wasm->capabilityAllowed("fd_write"));

  EXPECT_NE(wasm, nullptr);
  auto context = std::make_unique<TestContext>(wasm.get());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());

  // Expect proxy_log since allowed, but no call to WASI since restricted
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::info, Eq("after proxy_on_vm_start: written by proxy_log")));
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("WASI write to stdout"))).Times(0);
        return root_context;
      });
  wasm->start(plugin);
}

// test with both proxy_on_vm_start and fd_write allowed, but proxy_log restricted
TEST_P(WasmCommonTest, AllowWASI) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  auto vm_configuration = "allow_wasi";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_restriction_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities{
      {"proxy_on_vm_start", proxy_wasm::SanitizationConfig()},
      {"fd_write", proxy_wasm::SanitizationConfig()}};
  plugin->wasmConfig().allowedCapabilities() = allowed_capabilities;
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  // Restrict capabilities, but allow fd_write
  EXPECT_TRUE(wasm->capabilityAllowed("proxy_on_vm_start"));
  EXPECT_FALSE(wasm->capabilityAllowed("proxy_log"));
  EXPECT_TRUE(wasm->capabilityAllowed("fd_write"));

  EXPECT_NE(wasm, nullptr);
  auto context = std::make_unique<TestContext>(wasm.get());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());

  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::info, Eq("after proxy_on_vm_start: written by proxy_log")))
            .Times(0);
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("WASI write to stdout")));
        return root_context;
      });
  wasm->start(plugin);
}

// test a different callback besides proxy_on_vm_start
TEST_P(WasmCommonTest, AllowOnContextCreate) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  auto vm_configuration = "allow_on_context_create";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_restriction_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities{
      {"proxy_on_vm_start", proxy_wasm::SanitizationConfig()},
      {"proxy_on_context_create", proxy_wasm::SanitizationConfig()},
      {"proxy_log", proxy_wasm::SanitizationConfig()}};
  plugin->wasmConfig().allowedCapabilities() = allowed_capabilities;
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  // Restrict capabilities, but allow proxy_log
  EXPECT_TRUE(wasm->capabilityAllowed("proxy_on_vm_start"));
  EXPECT_TRUE(wasm->capabilityAllowed("proxy_on_context_create"));
  EXPECT_TRUE(wasm->capabilityAllowed("proxy_log"));

  EXPECT_NE(wasm, nullptr);
  auto context = std::make_unique<TestContext>(wasm.get());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());

  // Expect two calls to proxy_log, from proxy_on_vm_start and from proxy_on_context_create
  wasm->setCreateContextForTesting(
      nullptr, [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(wasm, plugin);
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::info, Eq("after proxy_on_vm_start: written by proxy_log")));
        EXPECT_CALL(*root_context, log_(spdlog::level::info,
                                        Eq("after proxy_on_context_create: written by proxy_log")));
        return root_context;
      });
  wasm->start(plugin);
}

// test that a copy-constructed thread-local Wasm still enforces the same policy
TEST_P(WasmCommonTest, ThreadLocalCopyRetainsEnforcement) {
  if (std::get<0>(GetParam()) == "null") {
    return;
  }
  auto vm_configuration = "thread_local_copy";

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  *plugin_config.mutable_vm_config()->mutable_runtime() =
      absl::StrCat("envoy.wasm.runtime.", std::get<0>(GetParam()));
  plugin_config.mutable_vm_config()->mutable_configuration()->set_value(vm_configuration);

  const auto code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(
      "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_restriction_cpp.wasm"));
  EXPECT_FALSE(code.empty());
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info_);
  auto vm_key = proxy_wasm::makeVmKey("", vm_configuration, code);
  proxy_wasm::AllowedCapabilitiesMap allowed_capabilities{
      {"proxy_on_vm_start", proxy_wasm::SanitizationConfig()},
      {"fd_write", proxy_wasm::SanitizationConfig()}};
  plugin->wasmConfig().allowedCapabilities() = allowed_capabilities;
  auto wasm = std::make_unique<Extensions::Common::Wasm::Wasm>(
      plugin->wasmConfig(), vm_key, scope_, *api_, cluster_manager_, *dispatcher_);

  // Restrict capabilities
  EXPECT_TRUE(wasm->capabilityAllowed("proxy_on_vm_start"));
  EXPECT_FALSE(wasm->capabilityAllowed("proxy_log"));
  EXPECT_TRUE(wasm->capabilityAllowed("fd_write"));

  EXPECT_NE(wasm, nullptr);
  auto context = std::make_unique<TestContext>(wasm.get());
  EXPECT_TRUE(wasm->load(code, true));
  EXPECT_TRUE(wasm->initialize());

  auto wasm_handle = std::make_shared<Extensions::Common::Wasm::WasmHandle>(std::move(wasm));
  auto thread_local_wasm = std::make_shared<Wasm>(wasm_handle, *dispatcher_);

  EXPECT_NE(thread_local_wasm, nullptr);
  context = std::make_unique<TestContext>(thread_local_wasm.get());
  EXPECT_TRUE(thread_local_wasm->initialize());

  EXPECT_TRUE(thread_local_wasm->capabilityAllowed("proxy_on_vm_start"));
  EXPECT_FALSE(thread_local_wasm->capabilityAllowed("proxy_log"));
  EXPECT_TRUE(thread_local_wasm->capabilityAllowed("fd_write"));

  // Module will call proxy_log, expect no call since all capabilities restricted
  thread_local_wasm->setCreateContextForTesting(
      nullptr, [](Wasm* thread_local_wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
        auto root_context = new TestContext(thread_local_wasm, plugin);
        EXPECT_CALL(*root_context,
                    log_(spdlog::level::info, Eq("after proxy_on_vm_start: written by proxy_log")))
            .Times(0);
        EXPECT_CALL(*root_context, log_(spdlog::level::info, Eq("WASI write to stdout")));
        return root_context;
      });
  thread_local_wasm->start(plugin);
}

class WasmCommonContextTest : public Common::Wasm::WasmHttpFilterTestBase<
                                  testing::TestWithParam<std::tuple<std::string, std::string>>> {
public:
  WasmCommonContextTest() = default;

  void setup(const std::string& code, std::string vm_configuration, std::string root_id = "") {
    setRootId(root_id);
    setVmConfiguration(vm_configuration);
    setupBase(std::get<0>(GetParam()), code,
              [](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) -> ContextBase* {
                return new TestContext(wasm, plugin);
              });
  }
  void setupContext() { setupFilterBase<TestContext>(); }

  TestContext& rootContext() { return *static_cast<TestContext*>(root_context_); }
  TestContext& context() { return *static_cast<TestContext*>(context_.get()); }
};

INSTANTIATE_TEST_SUITE_P(Runtimes, WasmCommonContextTest,
                         Envoy::Extensions::Common::Wasm::runtime_and_cpp_values);

TEST_P(WasmCommonContextTest, OnDnsResolve) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestContextCpp";
  }
  EXPECT_FALSE(code.empty());

  std::shared_ptr<Network::MockDnsResolver> dns_resolver(new Network::MockDnsResolver());
  NiceMock<Network::MockDnsResolverFactory> dns_resolver_factory;
  Registry::InjectFactory<Network::DnsResolverFactory> registered_dns_factory(dns_resolver_factory);
  EXPECT_CALL(dns_resolver_factory, createDnsResolver(_, _, _))
      .WillRepeatedly(Return(dns_resolver));
  Network::DnsResolver::ResolveCb dns_callback;
  Network::MockActiveDnsQuery active_dns_query;
  EXPECT_CALL(*dns_resolver, resolve(_, _, _))
      .WillRepeatedly(
          testing::DoAll(testing::SaveArg<2>(&dns_callback), Return(&active_dns_query)));

  setup(code, "context");
  setupContext();
  EXPECT_CALL(rootContext(), log_(spdlog::level::warn, Eq("TestRootContext::onResolveDns 1")));
  EXPECT_CALL(rootContext(), log_(spdlog::level::warn, Eq("TestRootContext::onResolveDns 2")));
  EXPECT_CALL(rootContext(), log_(spdlog::level::info,
                                  Eq("TestRootContext::onResolveDns dns 1001 192.168.1.101:0")));
  EXPECT_CALL(rootContext(), log_(spdlog::level::info,
                                  Eq("TestRootContext::onResolveDns dns 1001 192.168.1.102:0")));
  EXPECT_CALL(rootContext(), log_(spdlog::level::warn, Eq("TestRootContext::onDone 1")));

  dns_callback(
      Network::DnsResolver::ResolutionStatus::Completed, "",
      TestUtility::makeDnsResponse({"192.168.1.101", "192.168.1.102"}, std::chrono::seconds(1001)));

  rootContext().onResolveDns(1 /* token */, Envoy::Network::DnsResolver::ResolutionStatus::Failure,
                             {});
  if (std::get<0>(GetParam()) == "null") {
    rootContext().onTick(0);
  }
  if (std::get<0>(GetParam()) == "v8") {
    rootContext().onQueueReady(0);
  }
  // Wait till the Wasm is destroyed and then the late callback should do nothing.
  deferred_runner_.setFunction([dns_callback] {
    dns_callback(Network::DnsResolver::ResolutionStatus::Completed, "",
                 TestUtility::makeDnsResponse({"192.168.1.101", "192.168.1.102"},
                                              std::chrono::seconds(1001)));
  });
}

TEST_P(WasmCommonContextTest, EmptyContext) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestContextCpp";
  }
  EXPECT_FALSE(code.empty());

  setup(code, "context", "empty");
  setupContext();

  root_context_->onResolveDns(0, Envoy::Network::DnsResolver::ResolutionStatus::Completed, {});
  NiceMock<Envoy::Stats::MockMetricSnapshot> stats_snapshot;
  root_context_->onStatsUpdate(stats_snapshot);
  root_context_->validateConfiguration("", plugin_);
}

// test that we don't send the local reply twice when the wasm code panics
TEST_P(WasmCommonContextTest, LocalReplyWhenPanic) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    // Let's not cause crashes in Null VM
    return;
  }
  EXPECT_FALSE(code.empty());

  setup(code, "context", "panic during request processing");
  setupContext();
  // In the case of VM failure, failStream is called, so we need to make sure that we don't send the
  // local reply twice.
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                             testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                             testing::Eq("wasm_fail_stream")));

  // Create in-VM context.
  context().onCreate();
  EXPECT_EQ(proxy_wasm::FilterDataStatus::StopIterationNoBuffer, context().onRequestBody(0, false));
}

// test that in case -1 is send from wasm it propagate nullopt
TEST_P(WasmCommonContextTest, ProcessInvalidGRPCStatusCodeAsEmptyInLocalReply) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestContextCpp";
  }
  EXPECT_FALSE(code.empty());

  setup(code, "context", "send local reply grpc");
  setupContext();
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _))
      .WillOnce([this](Http::ResponseHeaderMap&, bool) { context().onResponseHeaders(0, false); });
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Envoy::Http::Code::OK, testing::Eq("body"), _,
                                                 testing::Eq(std::nullopt), testing::Eq("ok")));

  // Create in-VM context.
  context().onCreate();
  EXPECT_EQ(proxy_wasm::FilterDataStatus::StopIterationNoBuffer, context().onRequestBody(0, false));
}

// test that in case valid grpc status is send from wasm it propagate as it is
TEST_P(WasmCommonContextTest, ProcessValidGRPCStatusCodeAsEmptyInLocalReply) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestContextCpp";
  }
  EXPECT_FALSE(code.empty());

  setup(code, "context", "send local reply grpc");
  setupContext();
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, _))
      .WillOnce([this](Http::ResponseHeaderMap&, bool) { context().onResponseHeaders(0, false); });
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Envoy::Http::Code::OK, testing::Eq("body"), _,
                             testing::Eq(Grpc::Status::WellKnownGrpcStatus::PermissionDenied),
                             testing::Eq("ok")));

  // Create in-VM context.
  context().onCreate();
  EXPECT_EQ(proxy_wasm::FilterDataStatus::StopIterationNoBuffer, context().onRequestBody(1, false));
}

class WasmLocalReplyTest : public WasmCommonContextTest {
public:
  WasmLocalReplyTest() = default;

  void setup(const std::string& code, std::string vm_configuration, std::string root_id = "") {
    WasmCommonContextTest::setup(code, vm_configuration, root_id);
    filter_manager_ = std::make_unique<Http::DownstreamFilterManager>(
        filter_manager_callbacks_, dispatcher_, connection_, 0, nullptr, true, 10000,
        filter_factory_, local_reply_, protocol_, time_source_, filter_state_, overload_manager_);
    request_headers_ = Http::RequestHeaderMapPtr{
        new Http::TestRequestHeaderMapImpl{{":path", "/"}, {":method", "GET"}}};
    request_data_ = Envoy::Buffer::OwnedImpl("body");
  }

  Http::StreamFilterSharedPtr filter() { return context_; }

  Http::FilterFactoryCb createWasmFilter() {
    return [this](Http::FilterChainFactoryCallbacks& callbacks) {
      callbacks.addStreamFilter(filter());
    };
  }

  void setupContext() {
    WasmCommonContextTest::setupContext();
    ON_CALL(filter_factory_, createFilterChain(_))
        .WillByDefault([this](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
          auto factory = createWasmFilter();
          callbacks.setFilterConfigName("");
          factory(callbacks);
          return true;
        });
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers_)));
    filter_manager_->createDownstreamFilterChain();
    filter_manager_->requestHeadersInitialized();
  }

  std::unique_ptr<Http::DownstreamFilterManager> filter_manager_;
  NiceMock<Http::MockFilterManagerCallbacks> filter_manager_callbacks_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  NiceMock<Network::MockConnection> connection_;
  NiceMock<Envoy::Http::MockFilterChainFactory> filter_factory_;
  NiceMock<LocalReply::MockLocalReply> local_reply_;
  Http::Protocol protocol_{Http::Protocol::Http2};
  NiceMock<MockTimeSystem> time_source_;
  StreamInfo::FilterStateSharedPtr filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  NiceMock<Server::MockOverloadManager> overload_manager_;
  Http::RequestHeaderMapPtr request_headers_;
  Envoy::Buffer::OwnedImpl request_data_;
};

INSTANTIATE_TEST_SUITE_P(Runtimes, WasmLocalReplyTest,
                         Envoy::Extensions::Common::Wasm::runtime_and_cpp_values);

TEST_P(WasmLocalReplyTest, DuplicateLocalReply) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    // The name of the Null VM plugin.
    code = "CommonWasmTestContextCpp";
  }
  EXPECT_FALSE(code.empty());

  setup(code, "context", "send local reply twice");
  setupContext();

  // Even if sendLocalReply is called multiple times it should only generate a single
  // response to the client, so encodeHeaders should only be called once
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _));
  EXPECT_CALL(filter_manager_callbacks_, endStream());
  filter_manager_->decodeHeaders(*request_headers_, false);
  filter_manager_->decodeData(request_data_, true);
  filter_manager_->destroyFilters();
}

TEST_P(WasmLocalReplyTest, LocalReplyInRequestAndResponse) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    code = "CommonWasmTestContextCpp";
  }
  EXPECT_FALSE(code.empty());

  setup(code, "context", "local reply in request and response");
  setupContext();

  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _));
  EXPECT_CALL(filter_manager_callbacks_, endStream());
  filter_manager_->decodeHeaders(*request_headers_, false);
  filter_manager_->decodeData(request_data_, true);
  filter_manager_->destroyFilters();
}

TEST_P(WasmLocalReplyTest, PanicDuringResponse) {
  std::string code;
  if (std::get<0>(GetParam()) != "null") {
    code = TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
        "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));
  } else {
    // Let's not cause crashes in Null VM
    return;
  }
  EXPECT_FALSE(code.empty());

  setup(code, "context", "panic during response processing");
  setupContext();

  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  filter_manager_->decodeHeaders(*request_headers_, false);
  filter_manager_->decodeData(request_data_, true);
  filter_manager_->destroyFilters();
}

class PluginConfigTest : public testing::TestWithParam<std::tuple<std::string, std::string>> {
public:
  PluginConfigTest() = default;

  // NOLINTNEXTLINE(readability-identifier-naming)
  void SetUp() override { clearCodeCacheForTesting(); }

  void setUp(const std::string& plugin_config_yaml, bool singleton) {
    envoy::extensions::wasm::v3::PluginConfig plugin_config;
    TestUtility::loadFromYaml(plugin_config_yaml, plugin_config);
    plugin_config_ = std::make_shared<PluginConfig>(plugin_config, server_, server_.scope(),
                                                    server_.initManager(), singleton);
  }

  // The number of crashed VMs of the runtime. The stats store keeps it across test_func() runs.
  uint64_t crashedVms(const std::string& runtime) {
    auto counter = TestUtility::findCounter(
        server_.store_, absl::StrCat("wasm.envoy.wasm.runtime.", runtime, ".crashed"));
    return counter == nullptr ? 0 : counter->value();
  }

  void createContext() {
    context_ = plugin_config_->createContext();
    if (context_ != nullptr) {
      context_->setDecoderFilterCallbacks(decoder_callbacks_);
      context_->setEncoderFilterCallbacks(encoder_callbacks_);
      context_->onCreate();
    }
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> server_;
  PluginConfigSharedPtr plugin_config_;

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;

  std::shared_ptr<Context> context_;
};

INSTANTIATE_TEST_SUITE_P(PluginConfigRuntimes, PluginConfigTest,
                         Envoy::Extensions::Common::Wasm::runtime_and_cpp_values,
                         Envoy::Extensions::Common::Wasm::wasmTestParamsToString);

// The generic secrets are wired by the PluginConfig and do not depend on the runtime, so these
// tests only run with the Null VM.
constexpr absl::string_view GenericSecretPluginConfig = R"EOF(
name: secrets_test
vm_config:
  runtime: envoy.wasm.runtime.null
  code:
    local:
      inline_string: CommonWasmTestCpp
generic_secrets:
  key:
    name: {}
{}
)EOF";

TEST_P(PluginConfigTest, UnknownStaticGenericSecret) {
  if (std::get<0>(GetParam()) != "null") {
    return;
  }
  EXPECT_THROW_WITH_MESSAGE(
      setUp(fmt::format(GenericSecretPluginConfig, "does-not-exist", ""), false), EnvoyException,
      "Wasm plugin secrets_test: generic secret 'key' refers to an unknown static secret "
      "'does-not-exist'");
}

TEST_P(PluginConfigTest, SdsGenericSecretInitManager) {
  if (std::get<0>(GetParam()) != "null") {
    return;
  }
  const std::string yaml =
      fmt::format(GenericSecretPluginConfig, "api-key", "    sds_config:\n      ads: {}");

  for (const bool initialized : {false, true}) {
    SCOPED_TRACE(initialized);
    ON_CALL(server_.init_manager_, state())
        .WillByDefault(Return(initialized ? Init::Manager::State::Initialized
                                          : Init::Manager::State::Initializing));
    auto secret_manager = std::make_unique<NiceMock<Secret::MockSecretManager>>();
    // SDS secrets join the init manager, and warm, only while it has not initialized yet, because
    // adding a target to an initialized manager is an error.
    EXPECT_CALL(*secret_manager,
                findOrCreateGenericSecretProvider(
                    _, "api-key", _, testing::Truly([&](OptRef<Init::Manager> manager) {
                      return initialized
                                 ? !manager.has_value()
                                 : manager.has_value() && &manager.ref() == &server_.init_manager_;
                    }),
                    /*warm=*/!initialized))
        .WillOnce(Return(std::make_shared<NiceMock<Secret::MockGenericSecretConfigProvider>>()));
    server_.secret_manager_ = std::move(secret_manager);

    setUp(yaml, false);
    ASSERT_NE(nullptr, plugin_config_->plugin()->genericSecrets());
    plugin_config_.reset();
  }
}

TEST_P(PluginConfigTest, FailReloadPolicy) {
  auto [runtime, language] = GetParam();
  if (runtime == "null") {
    return;
  }

  const std::string runtime_name = runtime;

  const std::string code =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
          "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));

  auto test_func = [this, runtime_name, code](bool singleton) {
    const std::string plugin_config_yaml = fmt::format(
        R"EOF(
name: "{}_test_wasm_reload"
root_id: "panic during request processing"
failure_policy: FAIL_RELOAD
vm_config:
  runtime: "envoy.wasm.runtime.{}"
  allow_precompiled: true
  configuration:
      "@type": "type.googleapis.com/google.protobuf.StringValue"
      value: "some configuration"
  code:
    local:
      inline_bytes: "{}"
)EOF",
        singleton, runtime_name, Base64::encode(code.data(), code.size()));

    proxy_wasm::clearWasmCachesForTesting(); // clear the cache to make sure we get a new one wasm.

    setUp(plugin_config_yaml, singleton);
    Envoy::Buffer::OwnedImpl request_body;

    const uint64_t crashed_before = crashedVms(runtime_name);
    Wasm* initial_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, initial_wasm);
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::Ok);

    // Create first context.
    createContext();
    EXPECT_NE(nullptr, context_.get());
    EXPECT_EQ(crashedVms(runtime_name), crashed_before);

    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));

    // The wasm should be in runtime error state now.
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);

    // The crashed VM is counted once.
    EXPECT_EQ(crashedVms(runtime_name) - crashed_before, 1);

    // Wait 2 seconds to avoid possible backoff.
    server_.dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(2));

    // Create second context and reload the wasm vm will be reload automatically.
    createContext();
    EXPECT_NE(nullptr, context_.get());
    Wasm* context_wasm = context_->envoyWasm();

    EXPECT_NE(nullptr, context_wasm);
    EXPECT_NE(initial_wasm, context_wasm);
    EXPECT_EQ(context_wasm->fail_state(), proxy_wasm::FailState::Ok);

    EXPECT_EQ(plugin_config_->wasmStats().vm_reload_success_.value(), 1);
    EXPECT_EQ(plugin_config_->wasmStats().vm_reload_backoff_.value(), 0);

    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));

    // The wasm should be in runtime error state again.
    EXPECT_EQ(context_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);

    // The reloaded VM crashed too.
    EXPECT_EQ(crashedVms(runtime_name) - crashed_before, 2);

    // The wasm failed again and the PluginConfig::wasm() will try to reload again but will backoff.
    // The previous wasm will be returned.
    EXPECT_EQ(plugin_config_->wasm(), context_wasm);

    EXPECT_EQ(plugin_config_->wasmStats().vm_reload_success_.value(), 1);
    EXPECT_EQ(plugin_config_->wasmStats().vm_reload_backoff_.value(), 1);

    // Wait 2 seconds.
    server_.dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(2));

    // Now the wasm should be reloaded again after the backoff.
    Wasm* latest_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, latest_wasm);
    EXPECT_NE(context_wasm, latest_wasm);
    EXPECT_EQ(latest_wasm->fail_state(), proxy_wasm::FailState::Ok);

    // Mock another failure.
    latest_wasm->fail(proxy_wasm::FailState::MissingFunction, "mocked failure");

    // Wait 2 seconds.
    server_.dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(2));

    // No reload should happen because the fail state is not reloadable.
    EXPECT_EQ(plugin_config_->wasm(), latest_wasm);

    // Create a new context.
    createContext();
    EXPECT_NE(nullptr, context_.get());

    // Fallback to the FAIL_CLOSED policy.
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));
  };

  test_func(false);
  test_func(true);
}

TEST_P(PluginConfigTest, FailClosedPolicy) {
  auto [runtime, language] = GetParam();
  if (runtime == "null") {
    return;
  }

  const std::string runtime_name = runtime;

  const std::string code =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
          "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));

  auto test_func = [this, runtime_name, code](bool singleton) {
    const std::string plugin_config_yaml = fmt::format(
        R"EOF(
name: "{}_test_wasm_reload"
root_id: "panic during request processing"
failure_policy: FAIL_CLOSED
vm_config:
  runtime: "envoy.wasm.runtime.{}"
  allow_precompiled: true
  configuration:
      "@type": "type.googleapis.com/google.protobuf.StringValue"
      value: "some configuration"
  code:
    local:
      inline_bytes: "{}"
)EOF",
        singleton, runtime_name, Base64::encode(code.data(), code.size()));

    proxy_wasm::clearWasmCachesForTesting(); // clear the cache to make sure we get a new one wasm.

    setUp(plugin_config_yaml, singleton);
    Envoy::Buffer::OwnedImpl request_body;

    const uint64_t crashed_before = crashedVms(runtime_name);
    Wasm* initial_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, initial_wasm);
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::Ok);

    // Create first context.
    createContext();
    EXPECT_NE(nullptr, context_.get());
    EXPECT_EQ(crashedVms(runtime_name), crashed_before);

    // In the case of VM failure, failStream is called, so we need to make sure that we don't send
    // the local reply twice.
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));

    // The wasm should be in runtime error state.
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);
    EXPECT_EQ(crashedVms(runtime_name) - crashed_before, 1);

    // Wait 2 seconds.
    server_.dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(2));

    // Create second context but the wasm is not reloaded.
    createContext();
    EXPECT_NE(nullptr, context_.get());

    Wasm* latest_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, latest_wasm);
    EXPECT_EQ(latest_wasm, initial_wasm);
    EXPECT_EQ(latest_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);

    // Request will still fail because the wasm is not reloaded.
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));

    // Requests that fail on the crashed VM do not count it again.
    EXPECT_EQ(crashedVms(runtime_name) - crashed_before, 1);
  };

  test_func(false);
  test_func(true);
}

TEST_P(PluginConfigTest, FailUnspecifiedPolicy) {
  auto [runtime, language] = GetParam();
  if (runtime == "null") {
    return;
  }

  const std::string runtime_name = runtime;

  const std::string code =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
          "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));

  auto test_func = [this, runtime_name, code](bool singleton) {
    const std::string plugin_config_yaml = fmt::format(
        R"EOF(
name: "{}_test_wasm_reload"
root_id: "panic during request processing"
vm_config:
  runtime: "envoy.wasm.runtime.{}"
  allow_precompiled: true
  configuration:
      "@type": "type.googleapis.com/google.protobuf.StringValue"
      value: "some configuration"
  code:
    local:
      inline_bytes: "{}"
)EOF",
        singleton, runtime_name, Base64::encode(code.data(), code.size()));

    proxy_wasm::clearWasmCachesForTesting(); // clear the cache to make sure we get a new one wasm.

    setUp(plugin_config_yaml, singleton);
    Envoy::Buffer::OwnedImpl request_body;

    Wasm* initial_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, initial_wasm);
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::Ok);

    // Create first context.
    createContext();
    EXPECT_NE(nullptr, context_.get());

    // In the case of VM failure, failStream is called, so we need to make sure that we don't send
    // the local reply twice.
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));

    // The wasm should be in runtime error state.
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);

    // Wait 2 seconds.
    server_.dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(2));

    // Create second context but the wasm is not reloaded.
    createContext();
    EXPECT_NE(nullptr, context_.get());

    Wasm* latest_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, latest_wasm);
    EXPECT_EQ(latest_wasm, initial_wasm);
    EXPECT_EQ(latest_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);

    // Request will still fail because the wasm is not reloaded.
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));
  };

  test_func(false);
  test_func(true);
}

TEST_P(PluginConfigTest, FailOpenPolicy) {
  auto [runtime, language] = GetParam();
  if (runtime == "null") {
    return;
  }

  const std::string runtime_name = runtime;

  const std::string code =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
          "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));

  auto test_func = [this, runtime_name, code](bool singleton) {
    const std::string plugin_config_yaml = fmt::format(
        R"EOF(
name: "{}_test_wasm_reload"
root_id: "panic during request processing"
failure_policy: FAIL_OPEN
vm_config:
  runtime: "envoy.wasm.runtime.{}"
  allow_precompiled: true
  configuration:
      "@type": "type.googleapis.com/google.protobuf.StringValue"
      value: "some configuration"
  code:
    local:
      inline_bytes: "{}"
)EOF",
        singleton, runtime_name, Base64::encode(code.data(), code.size()));

    proxy_wasm::clearWasmCachesForTesting(); // clear the cache to make sure we get a new one wasm.

    setUp(plugin_config_yaml, singleton);
    Envoy::Buffer::OwnedImpl request_body;

    Wasm* initial_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, initial_wasm);
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::Ok);

    // Create first context.
    createContext();
    EXPECT_NE(nullptr, context_.get());

    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Envoy::Http::Code::ServiceUnavailable, testing::Eq(""), _,
                               testing::Eq(Grpc::Status::WellKnownGrpcStatus::Unavailable),
                               testing::Eq("wasm_fail_stream")));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              context_->decodeData(request_body, true));

    // The wasm should be in runtime error state.
    EXPECT_EQ(initial_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);

    // Wait 2 seconds.
    server_.dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(2));

    // Create second context but the wasm is not reloaded and empty context is returned.
    createContext();
    EXPECT_EQ(nullptr, context_.get());

    Wasm* latest_wasm = plugin_config_->wasm();
    EXPECT_NE(nullptr, latest_wasm);
    EXPECT_EQ(latest_wasm, initial_wasm);
    EXPECT_EQ(latest_wasm->fail_state(), proxy_wasm::FailState::RuntimeError);
  };

  test_func(false);
  test_func(true);
}

// The vm_memory_size gauge of a plugin reports the memory of the VMs serving it once the plugin is
// used, so plugins sharing a VM each report its full size.
TEST_P(PluginConfigTest, VmMemorySizeGauge) {
  auto [runtime, language] = GetParam();
  if (runtime == "null") {
    return;
  }

  const std::string code =
      TestEnvironment::readFileToStringForTest(TestEnvironment::substitute(absl::StrCat(
          "{{ test_rundir }}/test/extensions/common/wasm/test_data/test_context_cpp.wasm")));

  auto test_func = [this, runtime, code](bool singleton) {
    auto create_plugin_config = [&](absl::string_view name) {
      const std::string plugin_config_yaml = fmt::format(
          R"EOF(
name: "{}"
root_id: "panic during request processing"
vm_config:
  runtime: "envoy.wasm.runtime.{}"
  allow_precompiled: true
  configuration:
      "@type": "type.googleapis.com/google.protobuf.StringValue"
      value: "some configuration"
  code:
    local:
      inline_bytes: "{}"
)EOF",
          name, runtime, Base64::encode(code.data(), code.size()));
      envoy::extensions::wasm::v3::PluginConfig plugin_config;
      TestUtility::loadFromYaml(plugin_config_yaml, plugin_config);
      return std::make_shared<PluginConfig>(plugin_config, server_, server_.scope(),
                                            server_.initManager(), singleton);
    };

    proxy_wasm::clearWasmCachesForTesting(); // clear the cache to make sure we get a new one wasm.

    // Two plugins sharing the same VM.
    auto plugin_config_a = create_plugin_config("plugin_a");
    auto plugin_config_b = create_plugin_config("plugin_b");
    auto gauge_a = TestUtility::findGauge(server_.store_, "wasm.plugin_a.vm_memory_size");
    auto gauge_b = TestUtility::findGauge(server_.store_, "wasm.plugin_b.vm_memory_size");
    ASSERT_NE(nullptr, gauge_a);
    ASSERT_NE(nullptr, gauge_b);
    // Nothing is reported until the plugins are used.
    EXPECT_EQ(0, gauge_a->value());
    EXPECT_EQ(0, gauge_b->value());

    // Using a plugin reports the size of the VM serving it to that plugin only.
    EXPECT_NE(nullptr, plugin_config_a->createContext());
    Wasm* wasm = plugin_config_a->wasm();
    ASSERT_NE(nullptr, wasm);
    const uint64_t memory_size = wasm->wasm_vm()->getMemorySize();
    EXPECT_GT(memory_size, 0);
    EXPECT_EQ(memory_size, gauge_a->value());
    EXPECT_EQ(0, gauge_b->value());

    // The VM is shared, so the other plugin reports the same size once it is used.
    EXPECT_EQ(wasm, plugin_config_b->wasm());
    EXPECT_EQ(memory_size, gauge_b->value());

    // The runtime gauge also counts the VM.
    auto runtime_gauge = TestUtility::findGauge(
        server_.store_, absl::StrCat("wasm.envoy.wasm.runtime.", runtime, ".memory_size"));
    ASSERT_NE(nullptr, runtime_gauge);
    EXPECT_GE(runtime_gauge->value(), memory_size);

    // A failed VM is not sampled, so the plugin keeps the size last reported.
    wasm->fail(proxy_wasm::FailState::MissingFunction, "mocked failure");
    plugin_config_a->wasm();
    EXPECT_EQ(memory_size, gauge_a->value());

    // Removing a plugin removes its share.
    plugin_config_a.reset();
    EXPECT_EQ(0, gauge_a->value());
    EXPECT_EQ(memory_size, gauge_b->value());
    plugin_config_b.reset();
    EXPECT_EQ(0, gauge_b->value());
  };

  test_func(false);
  test_func(true);
}

} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy
