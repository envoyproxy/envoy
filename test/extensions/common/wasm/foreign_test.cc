#include "source/common/event/dispatcher_impl.h"
#include "source/common/network/filter_state_dst_address.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/tcp_proxy/tcp_proxy.h"
#include "source/extensions/clusters/original_dst/original_dst_cluster.h"
#include "source/extensions/common/wasm/ext/set_envoy_filter_state.pb.h"
#include "source/extensions/common/wasm/generic_secrets.h"
#include "source/extensions/common/wasm/wasm.h"

#include "test/extensions/common/wasm/wasm_runtime.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"
#include "test/test_common/wasm_base.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {

class TestContext : public Context {};

class ForeignTest : public testing::Test {
public:
  ForeignTest() = default;

  void initializeFilterCallbacks() { ctx_.initializeReadFilterCallbacks(read_filter_callbacks_); }

protected:
  TestContext ctx_;
  testing::NiceMock<Network::MockReadFilterCallbacks> read_filter_callbacks_;
};

TEST_F(ForeignTest, ForeignFunctionEdgeCaseTest) {
#ifndef WASM_USE_CEL_PARSER
  GTEST_SKIP() << "Skipping the test because the CEL parser is disabled";
#endif
  Stats::IsolatedStoreImpl stats_store;
  Api::ApiPtr api = Api::createApiForTest(stats_store);
  Upstream::MockClusterManager cluster_manager;
  Event::DispatcherPtr dispatcher(api->allocateDispatcher("wasm_test"));
  auto scope = Stats::ScopeSharedPtr(stats_store.createScope("wasm."));
  testing::NiceMock<LocalInfo::MockLocalInfo> local_info;

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info);
  Wasm wasm(plugin->wasmConfig(), "", scope, *api, cluster_manager, *dispatcher);
  proxy_wasm::current_context_ = &ctx_;

  auto function = proxy_wasm::getForeignFunction("expr_evaluate");
  ASSERT_NE(function, nullptr);
  auto result = function(wasm, "", [](size_t size) { return malloc(size); });
  EXPECT_EQ(result, WasmResult::BadArgument);
  result = function(wasm, "\xff\xff\xff\xff", [](size_t size) { return malloc(size); });
  EXPECT_NE(result, WasmResult::Ok);

  function = proxy_wasm::getForeignFunction("expr_delete");
  ASSERT_NE(function, nullptr);
  result = function(wasm, "", [](size_t size) { return malloc(size); });
  EXPECT_EQ(result, WasmResult::BadArgument);
}

TEST_F(ForeignTest, ForeignFunctionSetEnvoyFilterTest) {
  initializeFilterCallbacks(); // so that we can test setting filter state
  Stats::IsolatedStoreImpl stats_store;
  Api::ApiPtr api = Api::createApiForTest(stats_store);
  Upstream::MockClusterManager cluster_manager;
  Event::DispatcherPtr dispatcher(api->allocateDispatcher("wasm_test"));
  auto scope = Stats::ScopeSharedPtr(stats_store.createScope("wasm."));
  testing::NiceMock<LocalInfo::MockLocalInfo> local_info;

  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  auto plugin = std::make_shared<Extensions::Common::Wasm::Plugin>(plugin_config, local_info);
  Wasm wasm(plugin->wasmConfig(), "", scope, *api, cluster_manager, *dispatcher);
  proxy_wasm::current_context_ = &ctx_;

  auto function = proxy_wasm::getForeignFunction("set_envoy_filter_state");
  ASSERT_NE(function, nullptr);

  auto result = function(wasm, "bad_arg", [](size_t size) { return malloc(size); });
  EXPECT_EQ(result, WasmResult::BadArgument);

  envoy::source::extensions::common::wasm::SetEnvoyFilterStateArguments args;
  std::string in;

  args.set_path("invalid.path");
  args.set_value("unicorns");
  std::ignore = args.SerializeToString(&in);
  result = function(wasm, in, [](size_t size) { return malloc(size); });
  EXPECT_EQ(result, WasmResult::NotFound);

  auto* stream_info = ctx_.getRequestStreamInfo();
  ASSERT_NE(stream_info, nullptr);

  args.set_path(TcpProxy::PerConnectionCluster::key());
  args.set_value("unicorns");
  args.set_span(envoy::source::extensions::common::wasm::LifeSpan::DownstreamRequest);
  std::ignore = args.SerializeToString(&in);
  result = function(wasm, in, [](size_t size) { return malloc(size); });
  EXPECT_EQ(result, WasmResult::Ok);
  EXPECT_TRUE(stream_info->filterState()->hasData<TcpProxy::PerConnectionCluster>(
      TcpProxy::PerConnectionCluster::key()));

  args.set_path(Upstream::OriginalDstClusterFilterStateKey);
  args.set_value("1.2.3.4:80");
  args.set_span(envoy::source::extensions::common::wasm::LifeSpan::DownstreamRequest);
  std::ignore = args.SerializeToString(&in);
  result = function(wasm, in, [](size_t size) { return malloc(size); });
  EXPECT_EQ(result, WasmResult::Ok);
  EXPECT_TRUE(stream_info->filterState()->hasData<Network::AddressObject>(
      Upstream::OriginalDstClusterFilterStateKey));
}

class StreamForeignTest : public WasmPluginConfigTestBase<
                              testing::TestWithParam<std::tuple<std::string, std::string>>> {
public:
  StreamForeignTest() = default;
};

INSTANTIATE_TEST_SUITE_P(PluginConfigRuntimes, StreamForeignTest,
                         Envoy::Extensions::Common::Wasm::runtime_and_cpp_values,
                         Envoy::Extensions::Common::Wasm::wasmTestParamsToString);

TEST_P(StreamForeignTest, ForeignFunctionClearRouteCache) {
  auto [runtime, language] = GetParam();

  auto plugin_config = getWasmPluginConfigForTest(
      runtime, "test/extensions/common/wasm/test_data/test_context_cpp.wasm",
      "CommonWasmTestContextCpp", "send local reply twice");

  setUp(plugin_config);

  createStreamContext();

  proxy_wasm::current_context_ = context_.get();
  auto function = proxy_wasm::getForeignFunction("clear_route_cache");

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  function(*plugin_config_->wasm(), "", [](size_t size) { return malloc(size); });
}

class GetGenericSecretTest : public testing::Test {
protected:
  void SetUp() override {
    addStaticSecret(R"EOF(
name: api-key
generic_secret:
  secret:
    inline_string: "s3cr3t"
)EOF");
    addStaticSecret(R"EOF(
name: credentials
generic_secret:
  secrets:
    client_id:
      inline_string: "id"
)EOF");
    envoy::extensions::wasm::v3::PluginConfig config;
    TestUtility::loadFromYaml(R"EOF(
name: plugin
generic_secrets:
  key:
    name: api-key
  oauth:
    name: credentials
)EOF",
                              config);
    auto secrets = GenericSecrets::create(config, server_context_, std::nullopt);
    ASSERT_OK(secrets);
    plugin_ = std::make_shared<Plugin>(config, local_info_, std::move(secrets.value()));

    api_ = Api::createApiForTest(stats_store_);
    dispatcher_ = api_->allocateDispatcher("wasm_test");
    wasm_ = std::make_unique<Wasm>(plugin_->wasmConfig(), "", stats_store_.rootScope(), *api_,
                                   cluster_manager_, *dispatcher_);
    root_context_ = std::make_unique<Context>(wasm_.get(), plugin_);
    proxy_wasm::current_context_ = root_context_.get();

    function_ = proxy_wasm::getForeignFunction("get_generic_secret");
    ASSERT_NE(nullptr, function_);
  }

  void TearDown() override { proxy_wasm::current_context_ = nullptr; }

  void addStaticSecret(const std::string& yaml) {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    TestUtility::loadFromYaml(yaml, secret);
    ASSERT_OK(server_context_.secretManager().addStaticSecret(secret));
  }

  WasmResult call(absl::string_view arguments, std::string& result) {
    result.clear();
    return function_(*wasm_, arguments, [&result](size_t size) {
      result.resize(size);
      return result.data();
    });
  }

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  Stats::IsolatedStoreImpl stats_store_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  testing::NiceMock<Upstream::MockClusterManager> cluster_manager_;
  testing::NiceMock<LocalInfo::MockLocalInfo> local_info_;
  PluginSharedPtr plugin_;
  std::unique_ptr<Wasm> wasm_;
  std::unique_ptr<Context> root_context_;
  proxy_wasm::WasmForeignFunction function_;
};

TEST_F(GetGenericSecretTest, SingleValue) {
  std::string result;
  EXPECT_EQ(WasmResult::Ok, call("key", result));
  EXPECT_EQ("s3cr3t", result);
}

TEST_F(GetGenericSecretTest, Entry) {
  std::string result;
  EXPECT_EQ(WasmResult::Ok, call(absl::string_view("oauth\0client_id", 15), result));
  EXPECT_EQ("id", result);
  // A missing entry yields Ok without data, like a secret that has not been delivered yet.
  EXPECT_EQ(WasmResult::Ok, call(absl::string_view("oauth\0absent", 12), result));
  EXPECT_EQ("", result);
}

TEST_F(GetGenericSecretTest, UndeclaredName) {
  std::string result;
  // Secrets are looked up by their key in the plugin configuration, not by the secret name.
  EXPECT_EQ(WasmResult::NotFound, call("api-key", result));
  EXPECT_EQ(WasmResult::NotFound, call("other", result));
}

TEST_F(GetGenericSecretTest, EmptyName) {
  std::string result;
  EXPECT_EQ(WasmResult::BadArgument, call("", result));
  EXPECT_EQ(WasmResult::BadArgument, call(absl::string_view("\0client_id", 10), result));
}

TEST_F(GetGenericSecretTest, NoContext) {
  proxy_wasm::current_context_ = nullptr;
  std::string result;
  EXPECT_EQ(WasmResult::BadArgument, call("key", result));
}

TEST_F(GetGenericSecretTest, ContextWithoutPlugin) {
  Context context;
  proxy_wasm::current_context_ = &context;
  std::string result;
  EXPECT_EQ(WasmResult::BadArgument, call("key", result));
}

TEST_F(GetGenericSecretTest, PluginWithoutSecrets) {
  envoy::extensions::wasm::v3::PluginConfig config;
  auto plugin = std::make_shared<Plugin>(config, local_info_);
  Context context(wasm_.get(), plugin);
  proxy_wasm::current_context_ = &context;
  std::string result;
  EXPECT_EQ(WasmResult::NotFound, call("key", result));
}

// A plugin can make any context of its VM effective, including one of another plugin that shares
// the VM. The secrets are still those of the plugin the host called into.
TEST_F(GetGenericSecretTest, EffectiveContextOfAnotherPlugin) {
  envoy::extensions::wasm::v3::PluginConfig config;
  config.set_name("other-plugin");
  auto other_plugin = std::make_shared<Plugin>(config, local_info_);
  Context other_context(wasm_.get(), other_plugin);
  std::string result;

  // The other plugin cannot read this plugin's secrets through one of its contexts.
  proxy_wasm::current_context_ = &other_context;
  proxy_wasm::effective_context_id_ = root_context_->id();
  EXPECT_EQ(WasmResult::NotFound, call("key", result));

  // This plugin still reads its own secrets with the other plugin's context effective.
  proxy_wasm::current_context_ = root_context_.get();
  proxy_wasm::effective_context_id_ = other_context.id();
  EXPECT_EQ(WasmResult::Ok, call("key", result));
  EXPECT_EQ("s3cr3t", result);

  proxy_wasm::effective_context_id_ = 0;
}

TEST_F(GetGenericSecretTest, AllocationFailure) {
  EXPECT_EQ(WasmResult::InternalFailure,
            function_(*wasm_, "key", [](size_t) -> void* { return nullptr; }));
}

} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy
