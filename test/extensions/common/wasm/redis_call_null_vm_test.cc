#include "envoy/server/lifecycle_notifier.h"
#include "envoy/tcp/conn_pool.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/common/wasm/ext/redis_call.pb.h"
#include "source/extensions/common/wasm/wasm.h"
#include "source/extensions/filters/network/common/redis/codec_impl.h"

#include "test/mocks/init/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/network/connection.h"
#include "test/mocks/server/server_lifecycle_notifier.h"
#include "test/mocks/tcp/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"
#include "test/test_common/wasm_base.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {

namespace CommonRedis = ::Envoy::Extensions::NetworkFilters::Common::Redis;

using testing::_;

// Unlike RedisCallForeignTest, which invokes the host-side Context's callback plumbing directly,
// this fixture loads a real Null VM module (RedisCallNullPlugin, test_data/test_redis_call_cpp.cc)
// via the production createWasm()/getOrCreateThreadLocalPlugin() path, and asserts on log output
// the module only produces after decoding a RedisCallResult delivered through the real
// envoy_on_redis_call_result export.
class RedisCallNullVmTest : public testing::Test, public Event::TestUsingSimulatedTime {
public:
  static constexpr absl::string_view kCluster = "redis_cluster";

  // Intercepts the module's logWarn() calls, which for the Null VM runtime resolve directly to
  // Context::log() rather than a real ABI call -- same technique as wasm_test.cc's TestContext.
  class TestContext : public Context {
  public:
    using Context::Context;
    MOCK_CONTEXT_LOG_;
  };

  RedisCallNullVmTest()
      : api_(Api::createApiForTest(stats_store_, simTime())),
        dispatcher_(api_->allocateDispatcher("redis_call_null_vm_test")),
        scope_(stats_store_.createScope("")) {
    envoy::extensions::wasm::v3::PluginConfig plugin_config;
    plugin_config.mutable_vm_config()->set_vm_id("redis_call_null_vm_test");
    plugin_config.mutable_vm_config()->set_runtime("envoy.wasm.runtime.null");
    plugin_config.mutable_vm_config()->mutable_code()->mutable_local()->set_inline_bytes(
        "RedisCallNullPlugin");
    plugin_ = std::make_shared<Plugin>(plugin_config, local_info_);

    CreateContextFn create_root = [this](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) {
      root_context_ = new TestContext(wasm, plugin);
      return root_context_;
    };
    createWasm(
        plugin_, scope_, cluster_manager_, init_manager_, *dispatcher_, *api_, lifecycle_notifier_,
        remote_data_provider_, [this](WasmHandleSharedPtr wasm) { wasm_ = wasm; }, create_root);
    plugin_handle_ = getOrCreateThreadLocalPlugin(wasm_, plugin_, *dispatcher_, create_root);
    wasm_ = plugin_handle_->wasmHandle();
    proxy_wasm::current_context_ = root_context_;

    ON_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view(kCluster)))
        .WillByDefault(testing::Return(&thread_local_cluster_));
  }

  ~RedisCallNullVmTest() override { proxy_wasm::current_context_ = nullptr; }

  // Serializes RedisCallArguments and invokes the real "redis_call" foreign function, mirroring
  // what the loaded module does via proxy_call_foreign_function.
  WasmResult callRedis(absl::string_view cluster, const std::vector<std::string>& command_args,
                       std::string* result_buffer, uint32_t timeout_millis = 1000) {
    envoy::source::extensions::common::wasm::RedisCallArguments args;
    args.set_cluster(std::string(cluster));
    for (const auto& arg : command_args) {
      args.add_command_args(arg);
    }
    args.set_timeout_millis(timeout_millis);
    std::string serialized;
    std::ignore = args.SerializeToString(&serialized);
    auto function = proxy_wasm::getForeignFunction("redis_call");
    return function(*wasm_->wasm(), serialized, [result_buffer](size_t size) -> void* {
      result_buffer->resize(size);
      return result_buffer->data();
    });
  }

  static ::Envoy::Buffer::OwnedImpl simpleStringReply(absl::string_view s) {
    CommonRedis::RespValue value;
    value.type(CommonRedis::RespType::SimpleString);
    value.asString() = std::string(s);
    ::Envoy::Buffer::OwnedImpl buffer;
    CommonRedis::EncoderImpl().encode(value, buffer);
    return buffer;
  }

  Tcp::ConnectionPool::UpstreamCallbacks* startCallAndConnect(absl::string_view cluster,
                                                              const std::vector<std::string>& args,
                                                              std::string* result_buffer,
                                                              uint32_t timeout_millis = 1000) {
    EXPECT_EQ(callRedis(cluster, args, result_buffer, timeout_millis), WasmResult::Ok);
    Tcp::ConnectionPool::UpstreamCallbacks* captured = nullptr;
    EXPECT_CALL(*thread_local_cluster_.tcp_conn_pool_.connection_data_, addUpstreamCallbacks(_))
        .WillOnce([&captured](Tcp::ConnectionPool::UpstreamCallbacks& cb) { captured = &cb; });
    EXPECT_CALL(connection_, write(_, false));
    thread_local_cluster_.tcp_conn_pool_.poolReady(connection_);
    return captured;
  }

protected:
  Stats::IsolatedStoreImpl stats_store_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  Stats::ScopeSharedPtr scope_;
  testing::NiceMock<Upstream::MockClusterManager> cluster_manager_;
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster_;
  testing::NiceMock<Network::MockClientConnection> connection_;
  testing::NiceMock<LocalInfo::MockLocalInfo> local_info_;
  testing::NiceMock<Init::MockManager> init_manager_;
  testing::NiceMock<Server::MockServerLifecycleNotifier> lifecycle_notifier_;
  RemoteAsyncDataProviderPtr remote_data_provider_;
  std::shared_ptr<Plugin> plugin_;
  WasmHandleSharedPtr wasm_;
  PluginHandleSharedPtr plugin_handle_;
  TestContext* root_context_ = nullptr; // Unowned: owned by the Wasm's context registry.
};

TEST_F(RedisCallNullVmTest, SuccessRoundTripThroughRealModule) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"PING"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  EXPECT_CALL(*root_context_,
              log_(spdlog::level::warn,
                   testing::AllOf(testing::HasSubstr("status=1"), testing::HasSubstr("PONG"))));

  auto reply = simpleStringReply("PONG");
  upstream_callbacks->onUpstreamData(reply, false);
  // RedisCallHandler::onRespValue posts its completion rather than delivering it synchronously
  // (decode() is still on the stack); flushing that post is what actually dispatches into the
  // module's real envoy_on_redis_call_result export.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

TEST_F(RedisCallNullVmTest, FailureRoundTripThroughRealModule) {
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer), WasmResult::Ok);

  EXPECT_CALL(*root_context_, log_(spdlog::level::warn, testing::HasSubstr("status=2")));

  // onPoolFailure calls onRedisCallFailure, and so the module's envoy_on_redis_call_result export,
  // synchronously -- no dispatcher flush needed.
  thread_local_cluster_.tcp_conn_pool_.poolFailure(
      Tcp::ConnectionPool::PoolFailureReason::RemoteConnectionFailure);
}

// Covers ~Context()'s other branch, not exercised by the tests above: an outstanding call that had
// already connected (onPoolReady fired, so conn_data_ is set and cancel_handle_ is null) when the
// root Context is destroyed must close the connection, not invoke a null cancel_handle_.
TEST_F(RedisCallNullVmTest, OutstandingConnectedCallDestroyedByContextTeardownClosesConnection) {
  std::string stale_result;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "stale"}, &stale_result);
  ASSERT_NE(upstream_callbacks, nullptr);

  // Like httpCall/grpcCall, tearing down the context cancels the call silently: the connection is
  // closed, but the module never receives a result for it (no onRedisCallResult export call, so
  // no log_ call either).
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));
  plugin_handle_.reset(); // Runs ~Context() on root_context_ synchronously.
}

// Every test above delivers its result to root_context_, whose guest-side type
// (RedisCallNullPluginRootContext, test_data/test_redis_call_cpp.cc) overrides
// onRedisCallResult(). Production stream contexts (http/network filters) are non-root;
// test_redis_call_cpp.cc registers the generic EnvoyContext as their context factory, which does
// not override onRedisCallResult(), so delivery to one falls through to EnvoyContextBase's empty
// default (ext/envoy_proxy_wasm_api.h). This test creates such a stream context to exercise that
// default handler, and wasm_vm.cc's non-root dispatch branch that reaches it.
TEST_F(RedisCallNullVmTest, ResultDeliveredToNonRootContextUsesDefaultNoOpHandler) {
  auto stream_context =
      std::make_unique<TestContext>(wasm_->wasm().get(), root_context_->id(), plugin_handle_);
  stream_context->onCreate(); // Registers the guest-side EnvoyContext under this context id.

  proxy_wasm::current_context_ = stream_context.get();
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"PING"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  // Real redis_call() callers only have current_context_ set (non-null) for the duration of the
  // synchronous foreign-function call above; it reverts to nullptr once that call returns, same
  // as in production, before the asynchronous delivery below runs. Otherwise finishRedisCall()
  // (see its `current_context_ != nullptr` reentrancy check) wrongly thinks it's still
  // reentrantly nested inside some VM call, and defers itself via
  // Wasm::addAfterVmCallAction() -- a queue owned by the whole Wasm instance -- capturing a raw
  // stream_context pointer (the call's actual owner, regardless of what current_context_ points
  // to) that outlives stream_context itself (destroyed at the end of this test), and is only run
  // later during this fixture's teardown, on an already-dangling pointer.
  proxy_wasm::current_context_ = nullptr;

  // No log_ expectation: EnvoyContextBase::onRedisCallResult()'s default body is empty, so the
  // module never logs anything for this delivery.
  auto reply = simpleStringReply("PONG");
  upstream_callbacks->onUpstreamData(reply, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

// Unlike RedisCallNullVmTest above, which calls redis_call via a direct
// proxy_wasm::getForeignFunction() lookup, this fixture drives the plugin's own onConfigure()
// (test_data/test_redis_call_cpp.cc) to invoke proxy_call_foreign_function itself, exercising the
// real guest/host ABI boundary end to end.
class RedisCallAbiBoundaryTest : public testing::Test, public Event::TestUsingSimulatedTime {
public:
  static constexpr absl::string_view kCluster = "redis_cluster";

  class TestContext : public Context {
  public:
    using Context::Context;
    MOCK_CONTEXT_LOG_;
  };

  RedisCallAbiBoundaryTest()
      : api_(Api::createApiForTest(stats_store_, simTime())),
        dispatcher_(api_->allocateDispatcher("redis_call_abi_boundary_test")),
        scope_(stats_store_.createScope("")) {
    // Must be set up before createWasm()/getOrCreateThreadLocalPlugin() in each TEST_F below,
    // since those synchronously run the module's onConfigure() -- and so its
    // proxy_call_foreign_function("redis_call", ...) invocation.
    ON_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view(kCluster)))
        .WillByDefault(testing::Return(&thread_local_cluster_));
  }

  ~RedisCallAbiBoundaryTest() override { proxy_wasm::current_context_ = nullptr; }

  static std::string serializedArgs(absl::string_view cluster,
                                    const std::vector<std::string>& command_args,
                                    uint32_t timeout_millis) {
    envoy::source::extensions::common::wasm::RedisCallArguments args;
    args.set_cluster(std::string(cluster));
    for (const auto& arg : command_args) {
      args.add_command_args(arg);
    }
    args.set_timeout_millis(timeout_millis);
    std::string serialized;
    std::ignore = args.SerializeToString(&serialized);
    return serialized;
  }

protected:
  Stats::IsolatedStoreImpl stats_store_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  Stats::ScopeSharedPtr scope_;
  testing::NiceMock<Upstream::MockClusterManager> cluster_manager_;
  testing::NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster_;
  testing::NiceMock<LocalInfo::MockLocalInfo> local_info_;
  testing::NiceMock<Init::MockManager> init_manager_;
  testing::NiceMock<Server::MockServerLifecycleNotifier> lifecycle_notifier_;
  RemoteAsyncDataProviderPtr remote_data_provider_;
  std::shared_ptr<Plugin> plugin_;
  WasmHandleSharedPtr wasm_;
  PluginHandleSharedPtr plugin_handle_;
  TestContext* root_context_ = nullptr; // Unowned: owned by the Wasm's context registry.
};

TEST_F(RedisCallAbiBoundaryTest, SuccessStartsCallThroughRealAbi) {
  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  plugin_config.mutable_vm_config()->set_vm_id("redis_call_abi_boundary_test");
  plugin_config.mutable_vm_config()->set_runtime("envoy.wasm.runtime.null");
  plugin_config.mutable_vm_config()->mutable_code()->mutable_local()->set_inline_bytes(
      "RedisCallNullPlugin");
  plugin_config.mutable_configuration()->set_value(serializedArgs(kCluster, {"PING"}, 1000));
  plugin_ = std::make_shared<Plugin>(plugin_config, local_info_);

  CreateContextFn create_root = [this](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) {
    root_context_ = new TestContext(wasm, plugin);
    // Set here, before returning control to WasmBase::start()/configure() -- onConfigure() (and
    // so the real ABI call this test exists to verify) runs later in that same call, so an
    // expectation set only after getOrCreateThreadLocalPlugin() returns below would be too late
    // to observe it.
    EXPECT_CALL(*root_context_, log_(spdlog::level::warn, testing::HasSubstr("start_ok call_id=")));
    return root_context_;
  };
  createWasm(
      plugin_, scope_, cluster_manager_, init_manager_, *dispatcher_, *api_, lifecycle_notifier_,
      remote_data_provider_, [this](WasmHandleSharedPtr wasm) { wasm_ = wasm; }, create_root);
  plugin_handle_ = getOrCreateThreadLocalPlugin(wasm_, plugin_, *dispatcher_, create_root);
  wasm_ = plugin_handle_->wasmHandle();
  proxy_wasm::current_context_ = root_context_;

  // The call started above is left outstanding when the fixture tears down below. Like
  // httpCall/grpcCall, ~Context() cancels it silently -- no result is delivered through the real
  // ABI, so the module never logs a status for it.
}

TEST_F(RedisCallAbiBoundaryTest, EmptyCommandArgsIsBadArgumentThroughRealAbi) {
  envoy::extensions::wasm::v3::PluginConfig plugin_config;
  plugin_config.mutable_vm_config()->set_vm_id("redis_call_abi_boundary_test");
  plugin_config.mutable_vm_config()->set_runtime("envoy.wasm.runtime.null");
  plugin_config.mutable_vm_config()->mutable_code()->mutable_local()->set_inline_bytes(
      "RedisCallNullPlugin");
  plugin_config.mutable_configuration()->set_value(serializedArgs(kCluster, {}, 1000));
  plugin_ = std::make_shared<Plugin>(plugin_config, local_info_);

  CreateContextFn create_root = [this](Wasm* wasm, const std::shared_ptr<Plugin>& plugin) {
    root_context_ = new TestContext(wasm, plugin);
    EXPECT_CALL(*root_context_, log_(spdlog::level::warn, testing::HasSubstr("start_status=2")));
    return root_context_;
  };
  createWasm(
      plugin_, scope_, cluster_manager_, init_manager_, *dispatcher_, *api_, lifecycle_notifier_,
      remote_data_provider_, [this](WasmHandleSharedPtr wasm) { wasm_ = wasm; }, create_root);
  plugin_handle_ = getOrCreateThreadLocalPlugin(wasm_, plugin_, *dispatcher_, create_root);
  wasm_ = plugin_handle_->wasmHandle();
  proxy_wasm::current_context_ = root_context_;
}

} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy
