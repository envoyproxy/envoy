#include <limits>

#include "envoy/tcp/conn_pool.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/common/wasm/ext/redis_call.pb.h"
#include "source/extensions/common/wasm/wasm.h"
#include "source/extensions/filters/network/common/redis/codec_impl.h"

#include "test/mocks/local_info/mocks.h"
#include "test/mocks/network/connection.h"
#include "test/mocks/tcp/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Wasm {

namespace CommonRedis = ::Envoy::Extensions::NetworkFilters::Common::Redis;

using testing::_;

// Unlike RedisCallNullVmTest (redis_call_null_vm_test.cc), which loads a real Null VM module and
// asserts on log output the module produces after decoding a delivered RedisCallResult, this
// fixture invokes the host-side Context's callback plumbing directly, via
// Wasm::setOnRedisCallResultForTesting() standing in for a loaded module's exported
// envoy_on_redis_call_result -- letting it exercise RESP2 wire-contract/timing/reentrancy details
// without a wasm binary.
class RedisCallForeignTest : public testing::Test, public Event::TestUsingSimulatedTime {
public:
  static constexpr absl::string_view kCluster = "redis_cluster";

  RedisCallForeignTest()
      : api_(Api::createApiForTest(stats_store_, simTime())),
        dispatcher_(api_->allocateDispatcher("wasm_test")), scope_(stats_store_.createScope("")) {
    envoy::extensions::wasm::v3::PluginConfig plugin_config;
    // The null runtime provides a real (if otherwise unused) WasmVm shell with no bytecode/module
    // -- otherwise WasmBase's constructor immediately sets failed_ =
    // FailState::UnableToCreateVm, which finishRedisCall() checks via envoyWasm()->isFailed()
    // before ever invoking on_redis_call_result_.
    plugin_config.mutable_vm_config()->set_runtime("envoy.wasm.runtime.null");
    plugin_ = std::make_shared<Plugin>(plugin_config, local_info_);
    wasm_ = std::make_shared<Wasm>(plugin_->wasmConfig(), "", scope_, *api_, cluster_manager_,
                                   *dispatcher_);
    context_ = std::make_unique<Context>(wasm_.get(), plugin_);

    // Test-only stand-in for a loaded module's exported envoy_on_redis_call_result, capturing
    // exactly what finishRedisCall() delivers -- the same contract test_redis_call_cpp.cc's real
    // onRedisCallResult() consumes via getBufferBytes(WasmBufferType::CallData, ...).
    wasm_->setOnRedisCallResultForTesting(
        [this](proxy_wasm::ContextBase* ctx, proxy_wasm::Word context_id, proxy_wasm::Word call_id,
               proxy_wasm::Word data_size) {
          ++delivery_count_;
          delivered_context_id_ = context_id.u32();
          delivered_call_id_ = call_id.u32();
          auto* buffer =
              static_cast<Buffer*>(static_cast<Context*>(ctx)->getBuffer(WasmBufferType::CallData));
          ASSERT_NE(buffer, nullptr);
          EXPECT_EQ(buffer->size(), data_size.u32());
          delivered_data_ = buffer->toStringForTesting();
        });

    ON_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view(kCluster)))
        .WillByDefault(testing::Return(&thread_local_cluster_));
  }

  ~RedisCallForeignTest() override { proxy_wasm::current_context_ = nullptr; }

  // Serializes RedisCallArguments and invokes the real "redis_call" foreign function, mirroring
  // what a Wasm module does via proxy_call_foreign_function. timeout_millis is mandatory (see
  // Context::redisCall()); defaults to an arbitrary valid value for tests that don't care.
  //
  // Scopes current_context_/after_vm_call_actions_ exactly the way a real guest-call dispatch
  // does (see e.g. ContextBase::onConfigure plus the per-VM-backend module-call wrappers in
  // proxy-wasm-cpp-host): DeferAfterCallActions is constructed first (so it destructs last) and
  // SaveRestoreContext second (so it destructs first), both scoped tightly around the single
  // foreign-function invocation. This matters because finishRedisCall() defers via
  // addAfterVmCallAction() rather than reentering the guest when current_context_ is non-null
  // (e.g. a synchronous newConnection() failure, still on this call's stack) -- without this
  // scoping, current_context_ would stay set for the test's entire lifetime and nothing would
  // ever flush that deferred action. `issuing_context` defaults to the fixture's root-ish
  // context_, but a test exercising a stream-level context (see
  // StreamContextDestructionCancelsAndDeliversFailureToIt) passes that context instead, exactly
  // as a module issuing redis_call from a stream context would.
  WasmResult callRedis(absl::string_view cluster, const std::vector<std::string>& command_args,
                       std::string* result_buffer, uint32_t timeout_millis = 1000,
                       proxy_wasm::ContextBase* issuing_context = nullptr) {
    envoy::source::extensions::common::wasm::RedisCallArguments args;
    args.set_cluster(std::string(cluster));
    for (const auto& arg : command_args) {
      args.add_command_args(arg);
    }
    args.set_timeout_millis(timeout_millis);
    std::string serialized;
    std::ignore = args.SerializeToString(&serialized);
    auto function = proxy_wasm::getForeignFunction("redis_call");
    proxy_wasm::ContextBase* context =
        issuing_context != nullptr ? issuing_context : context_.get();
    proxy_wasm::DeferAfterCallActions actions(context);
    proxy_wasm::SaveRestoreContext saved_context(context);
    return function(*wasm_, serialized, [result_buffer](size_t size) -> void* {
      result_buffer->resize(size);
      return result_buffer->data();
    });
  }

  // Encodes a RESP2 simple string reply, exactly what onPoolReady's peer would write back onto
  // the connection, for feeding into the captured Tcp::ConnectionPool::UpstreamCallbacks.
  static ::Envoy::Buffer::OwnedImpl simpleStringReply(absl::string_view s) {
    CommonRedis::RespValue value;
    value.type(CommonRedis::RespType::SimpleString);
    value.asString() = std::string(s);
    ::Envoy::Buffer::OwnedImpl buffer;
    CommonRedis::EncoderImpl().encode(value, buffer);
    return buffer;
  }

  // Encodes an arbitrary RESP2 reply the same way simpleStringReply() does above, for Finding
  // #5's result-byte-contract tests (integer, null, binary bulk string, error, nested array).
  static ::Envoy::Buffer::OwnedImpl encodedReply(const CommonRedis::RespValue& value) {
    ::Envoy::Buffer::OwnedImpl buffer;
    CommonRedis::EncoderImpl().encode(value, buffer);
    return buffer;
  }

  // Issues a call, drives the pool to onPoolReady, and returns the UpstreamCallbacks the handler
  // registered via addUpstreamCallbacks so the test can simulate the peer's reply/close.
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

  // Parses the most recently delivered RedisCallResult (see setOnRedisCallResultForTesting above)
  // -- requires at least one delivery to have actually happened, so a bug that silently drops a
  // delivery fails loudly here rather than parsing a stale or empty result.
  envoy::source::extensions::common::wasm::RedisCallResult lastDeliveredResult() {
    EXPECT_GE(delivery_count_, 1);
    envoy::source::extensions::common::wasm::RedisCallResult result;
    EXPECT_TRUE(result.ParseFromString(delivered_data_));
    return result;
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
  std::shared_ptr<Plugin> plugin_;
  std::shared_ptr<Wasm> wasm_;
  std::unique_ptr<Context> context_;

  int delivery_count_ = 0;
  uint32_t delivered_context_id_ = 0;
  uint32_t delivered_call_id_ = 0;
  std::string delivered_data_;
};

TEST_F(RedisCallForeignTest, SuccessRoundTrip) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"PING"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  envoy::source::extensions::common::wasm::RedisCallStartResult start_result;
  ASSERT_TRUE(start_result.ParseFromString(result_buffer));

  // Nothing has been delivered yet: the reply hasn't arrived.
  EXPECT_EQ(delivery_count_, 0);

  auto reply = simpleStringReply("PONG");
  upstream_callbacks->onUpstreamData(reply, false);
  // onRespValue defers completion via dispatcher().post(); flush it.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(delivered_context_id_, context_->id());
  EXPECT_EQ(delivered_call_id_, start_result.call_id());
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.call_id(), start_result.call_id());
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_THAT(redis_result.response(), testing::HasSubstr("PONG"));
}

// Asserts the literal RESP2 bytes written upstream, catching wrong-protocol regressions (bad
// length prefix, missing CRLF, wrong element count) that status/content-only tests would miss.
TEST_F(RedisCallForeignTest, WriteSerializesSingleArgCommandAsExactResp2Bytes) {
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"PING"}, &result_buffer), WasmResult::Ok);

  std::string written;
  EXPECT_CALL(*thread_local_cluster_.tcp_conn_pool_.connection_data_, addUpstreamCallbacks(_));
  EXPECT_CALL(connection_, write(_, false))
      .WillOnce([&written](::Envoy::Buffer::Instance& data, bool) { written = data.toString(); });
  thread_local_cluster_.tcp_conn_pool_.poolReady(connection_);

  EXPECT_EQ(written, "*1\r\n$4\r\nPING\r\n");
}

TEST_F(RedisCallForeignTest, WriteSerializesMultiArgCommandAsExactResp2Bytes) {
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"SET", "foo", "bar"}, &result_buffer), WasmResult::Ok);

  std::string written;
  EXPECT_CALL(*thread_local_cluster_.tcp_conn_pool_.connection_data_, addUpstreamCallbacks(_));
  EXPECT_CALL(connection_, write(_, false))
      .WillOnce([&written](::Envoy::Buffer::Instance& data, bool) { written = data.toString(); });
  thread_local_cluster_.tcp_conn_pool_.poolReady(connection_);

  EXPECT_EQ(written, "*3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$3\r\nbar\r\n");
}

// Binary-safe: an argument containing embedded NUL/CR/LF bytes must come through length-prefixed
// and byte-exact, not truncated at the first embedded NUL (as a naive C-string-based path would)
// or corrupted by treating the embedded CR/LF as framing.
TEST_F(RedisCallForeignTest, WriteSerializesBinaryArgWithEmbeddedNulAndCrlfAsExactResp2Bytes) {
  std::string binary_arg = std::string("a\0b\r\nc", 6);
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"SET", "key", binary_arg}, &result_buffer), WasmResult::Ok);

  std::string written;
  EXPECT_CALL(*thread_local_cluster_.tcp_conn_pool_.connection_data_, addUpstreamCallbacks(_));
  EXPECT_CALL(connection_, write(_, false))
      .WillOnce([&written](::Envoy::Buffer::Instance& data, bool) { written = data.toString(); });
  thread_local_cluster_.tcp_conn_pool_.poolReady(connection_);

  std::string expected = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$6\r\n" + binary_arg + "\r\n";
  EXPECT_EQ(written, expected);
}

// The delivered result is a RESP2 re-encoding of what the decoder parsed (see
// RedisCallHandler::deliverSuccess), not the original wire bytes -- assert the exact re-encoded
// bytes per reply shape, not just a substring match.
TEST_F(RedisCallForeignTest, ResultBytesForIntegerReplyAreExactResp2) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"INCR", "counter"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  CommonRedis::RespValue value;
  value.type(CommonRedis::RespType::Integer);
  value.asInteger() = 42;
  auto reply = encodedReply(value);
  upstream_callbacks->onUpstreamData(reply, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_EQ(redis_result.response(), ":42\r\n");
}

TEST_F(RedisCallForeignTest, ResultBytesForNullReplyAreExactResp2) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "missing"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  CommonRedis::RespValue value;
  value.type(CommonRedis::RespType::Null);
  auto reply = encodedReply(value);
  upstream_callbacks->onUpstreamData(reply, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  // RESP2 has no native null type -- a null bulk string ("$-1\r\n"), not RESP3's "_\r\n".
  EXPECT_EQ(redis_result.response(), "$-1\r\n");
}

TEST_F(RedisCallForeignTest, ResultBytesForBinaryBulkStringReplyAreExactResp2) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "binkey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  // Embedded NUL/CR/LF: the length prefix, not a terminator, is what must bound this value on
  // both the wire-in (decode) and wire-out (re-encode) sides.
  std::string binary_payload = std::string("a\0b\r\nc", 6);
  CommonRedis::RespValue value;
  value.type(CommonRedis::RespType::BulkString);
  value.asString() = binary_payload;
  auto reply = encodedReply(value);
  upstream_callbacks->onUpstreamData(reply, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_EQ(redis_result.response(), "$6\r\n" + binary_payload + "\r\n");
}

TEST_F(RedisCallForeignTest, ResultBytesForErrorReplyAreExactResp2) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "wrongtype"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  CommonRedis::RespValue value;
  value.type(CommonRedis::RespType::Error);
  value.asString() = "WRONGTYPE Operation against a key holding the wrong kind of value";
  auto reply = encodedReply(value);
  upstream_callbacks->onUpstreamData(reply, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  // A Redis-level error reply is still a successfully-completed call from redis_call()'s own
  // perspective (see RedisCallHandler::deliverSuccess) -- RedisCallResult::Ok, not Failure; the
  // error itself is surfaced in the response bytes for the module to interpret.
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_EQ(redis_result.response(),
            "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n");
}

TEST_F(RedisCallForeignTest, ResultBytesForNestedArrayReplyAreExactResp2) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"HGETALL", "myhash"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  // ["field1", "value1", ["nested1", "nested2"]] -- a flat bulk-string pair followed by a nested
  // array, to exercise recursive re-encoding rather than just a flat list of scalars.
  CommonRedis::RespValue nested;
  nested.type(CommonRedis::RespType::Array);
  std::vector<CommonRedis::RespValue> nested_elements(2);
  nested_elements[0].type(CommonRedis::RespType::BulkString);
  nested_elements[0].asString() = "nested1";
  nested_elements[1].type(CommonRedis::RespType::BulkString);
  nested_elements[1].asString() = "nested2";
  nested.asArray().swap(nested_elements);

  CommonRedis::RespValue value;
  value.type(CommonRedis::RespType::Array);
  std::vector<CommonRedis::RespValue> elements(3);
  elements[0].type(CommonRedis::RespType::BulkString);
  elements[0].asString() = "field1";
  elements[1].type(CommonRedis::RespType::BulkString);
  elements[1].asString() = "value1";
  elements[2] = nested;
  value.asArray().swap(elements);

  auto reply = encodedReply(value);
  upstream_callbacks->onUpstreamData(reply, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_EQ(redis_result.response(),
            "*3\r\n$6\r\nfield1\r\n$6\r\nvalue1\r\n*2\r\n$7\r\nnested1\r\n$7\r\nnested2\r\n");
}

TEST_F(RedisCallForeignTest, PoolFailureCompletesSynchronously) {
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer), WasmResult::Ok);

  thread_local_cluster_.tcp_conn_pool_.poolFailure(
      Tcp::ConnectionPool::PoolFailureReason::RemoteConnectionFailure);

  // onPoolFailure completes synchronously -- no dispatcher post needed.
  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
  EXPECT_TRUE(redis_result.response().empty());
}

TEST_F(RedisCallForeignTest, NewConnectionFailsSynchronously) {
  // Unlike PoolFailureCompletesSynchronously above (whose poolFailure() call happens after
  // callRedis() has already returned), this simulates newConnection() itself failing before
  // returning a Cancellable -- e.g. a circuit-breaker overflow -- by invoking onPoolFailure()
  // synchronously, still on redisCall()'s own call stack. That is what finishRedisCall()'s
  // current_context_ check guards against reentering the guest for (see its comment); this
  // exercises that defer-and-flush path end-to-end rather than just the normal case where
  // current_context_ is already null by the time the failure is reported.
  EXPECT_CALL(thread_local_cluster_.tcp_conn_pool_, newConnection(_))
      .WillOnce([this](Tcp::ConnectionPool::Callbacks& cb) -> Tcp::ConnectionPool::Cancellable* {
        cb.onPoolFailure(Tcp::ConnectionPool::PoolFailureReason::Overflow, "",
                         thread_local_cluster_.tcp_conn_pool_.host_);
        return nullptr;
      });

  std::string result_buffer;
  EXPECT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer), WasmResult::Ok);

  // The deferred completion is flushed before callRedis() itself returns: no dispatcher post
  // needed.
  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
  EXPECT_TRUE(redis_result.response().empty());
}

TEST_F(RedisCallForeignTest, ConnectionDropAfterPoolReadyIsDeferredFailure) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  upstream_callbacks->onEvent(Network::ConnectionEvent::RemoteClose);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(lastDeliveredResult().status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
}

TEST_F(RedisCallForeignTest, RootDestroyedAfterDeferredCompletionPostedIsSafe) {
  // RedisCallHandler::onRespValue/deferredFailure post the actual completion to the dispatcher
  // rather than completing inline (see their comments), capturing the Context* plus its alive_
  // flag. Destroying the Context between that post and the dispatcher running it must not leave
  // the posted lambda holding a dangling pointer. Like httpCall/grpcCall, destroying the context
  // cancels the call silently -- no result is delivered for it, either by the destruction itself
  // or by the already-posted completion once it runs.
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  upstream_callbacks->onEvent(Network::ConnectionEvent::RemoteClose);
  // deferredFailure() has posted the completion to the dispatcher; it has not run yet.

  context_.reset();

  // ~Context() flips *alive_ to false before cancelOutstandingRedisCalls() runs, so the posted
  // completion above is guaranteed to no-op instead of dereferencing the now-destroyed Context.
  // conn_data_ was already nulled by deferredFailure() above, so cancelOutstandingRedisCalls() has
  // nothing left to cancel either -- no result is delivered.
  EXPECT_EQ(delivery_count_, 0);

  // Running the already-posted completion must still be a safe no-op.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(delivery_count_, 0);
}

TEST_F(RedisCallForeignTest, ProtocolErrorOnMalformedReplyCompletesSynchronously) {
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  // '?' is not a valid RESP2 type marker.
  ::Envoy::Buffer::OwnedImpl malformed("?garbage\r\n");
  // decode() never drains the buffer on a thrown ProtocolError, so the malformed bytes are still
  // sitting unread on the connection; releasing it back to the pool instead of closing it would
  // let a later call acquire it and desynchronize on them. Assert the connection is actually
  // closed, not just that the call fails -- a nulled conn_data_ without this close would still
  // report Failure below.
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));
  upstream_callbacks->onUpstreamData(malformed, false);

  // The ProtocolError catch branch completes synchronously -- no dispatcher post needed.
  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(lastDeliveredResult().status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
}

TEST_F(RedisCallForeignTest, ZeroLengthFirstReadDoesNotBypassFirstByteCheck) {
  // Regression coverage for a bug where the first-byte RESP-type check was gated on
  // `decoder_ == nullptr` instead of its own "have I checked yet" flag. A data.length() == 0
  // first call would skip the `if (data.length() > 0)` guard around the check but still construct
  // decoder_ unconditionally right below it; a later call with real but non-RESP bytes would then
  // find decoder_ already non-null and skip the whole block -- including the check -- letting a
  // non-RESP reply (e.g. an HTTP error page from a misconfigured upstream) get fed straight into
  // decode() as if it were valid RESP2.
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  ::Envoy::Buffer::OwnedImpl empty;
  upstream_callbacks->onUpstreamData(empty, false);
  EXPECT_EQ(delivery_count_, 0); // Nothing decided yet; the empty read is just ignored.

  // 'H' (as in "HTTP/1.1 500 ...") is not a valid RESP2 type marker.
  ::Envoy::Buffer::OwnedImpl non_resp("HTTP/1.1 500 Internal Server Error\r\n");
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));
  upstream_callbacks->onUpstreamData(non_resp, false);

  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(lastDeliveredResult().status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
}

TEST_F(RedisCallForeignTest, MalformedBytesAfterValidReplyDeliverFirstResultNotFailure) {
  // Unlike ProtocolErrorOnMalformedReplyCompletesSynchronously above (no valid reply ever
  // decoded), this feeds a complete, valid reply immediately followed, in the same read, by
  // malformed RESP2 bytes. decode() calls onRespValue() for the valid reply first -- which sets
  // completing_ and posts the real completion via dispatcher().post() (see its comment) -- before
  // throwing ProtocolError for the malformed trailer later in the same decode() call. Regression
  // coverage for the bug where onUpstreamData()'s catch block called onRedisCallFailure()
  // unconditionally, racing ahead of the already-posted deferred success, erasing the handler
  // first so finishRedisCall()'s re-entrant-safe find() guard silently turned the posted success
  // into a no-op -- reporting Failure for a call that actually received a valid reply. The
  // connection must still be closed either way: trailing garbage is a real protocol violation and
  // the connection cannot be trusted for reuse.
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  auto valid_reply = simpleStringReply("PONG");
  ::Envoy::Buffer::OwnedImpl mixed;
  mixed.add(valid_reply.toString());
  mixed.add("?garbage\r\n"); // '?' is not a valid RESP2 type marker.

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));
  upstream_callbacks->onUpstreamData(mixed, false);
  // onRespValue defers the real completion via dispatcher().post(); flush it.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_THAT(redis_result.response(), testing::HasSubstr("PONG"));
}

TEST_F(RedisCallForeignTest, ClusterNotFound) {
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view("unknown_cluster")))
      .WillOnce(testing::Return(nullptr));

  std::string result_buffer;
  auto result = callRedis("unknown_cluster", {"PING"}, &result_buffer);
  EXPECT_EQ(result, WasmResult::BadArgument);
}

TEST_F(RedisCallForeignTest, NoConnectionPoolAvailable) {
  EXPECT_CALL(thread_local_cluster_, tcpConnPool(testing::_, testing::_))
      .WillOnce(testing::Return(std::nullopt));

  std::string result_buffer;
  auto result = callRedis(kCluster, {"PING"}, &result_buffer);
  EXPECT_EQ(result, WasmResult::BadArgument);
}

TEST_F(RedisCallForeignTest, EmptyCommandArgsIsBadArgument) {
  std::string result_buffer;
  auto result = callRedis(kCluster, {}, &result_buffer);
  EXPECT_EQ(result, WasmResult::BadArgument);
}

TEST_F(RedisCallForeignTest, UnsafeCommandIsRejected) {
  // AUTH/SUBSCRIBE (and the rest of isUnsafeRedisCommand()'s denylist, see context.cc) mutate
  // connection state or produce more than one reply -- unsafe given the connection is released
  // back to the shared pool after exactly one reply. Rejected before a connection is ever
  // acquired, matching clusterNotFound/NoConnectionPoolAvailable's synchronous BadArgument.
  EXPECT_CALL(thread_local_cluster_, tcpConnPool(testing::_, testing::_)).Times(0);

  std::string result_buffer;
  EXPECT_EQ(callRedis(kCluster, {"AUTH", "password"}, &result_buffer), WasmResult::BadArgument);
  // Matching is case-insensitive.
  EXPECT_EQ(callRedis(kCluster, {"subscribe", "channel"}, &result_buffer), WasmResult::BadArgument);
  EXPECT_EQ(callRedis(kCluster, {"MULTI"}, &result_buffer), WasmResult::BadArgument);
  // CLIENT TRACKING/REPLY mutate per-connection state/reply behavior; on the denylist wholesale
  // rather than per-subcommand.
  EXPECT_EQ(callRedis(kCluster, {"CLIENT", "TRACKING", "ON"}, &result_buffer),
            WasmResult::BadArgument);
  EXPECT_EQ(callRedis(kCluster, {"CLIENT", "REPLY", "OFF"}, &result_buffer),
            WasmResult::BadArgument);
  // READONLY/READWRITE/ASKING alter per-connection cluster-routing mode.
  EXPECT_EQ(callRedis(kCluster, {"READONLY"}, &result_buffer), WasmResult::BadArgument);
  EXPECT_EQ(callRedis(kCluster, {"READWRITE"}, &result_buffer), WasmResult::BadArgument);
  EXPECT_EQ(callRedis(kCluster, {"ASKING"}, &result_buffer), WasmResult::BadArgument);
  // SYNC/PSYNC/REPLCONF enter replication streaming, producing an unbounded stream of replies.
  EXPECT_EQ(callRedis(kCluster, {"SYNC"}, &result_buffer), WasmResult::BadArgument);
  EXPECT_EQ(callRedis(kCluster, {"PSYNC"}, &result_buffer), WasmResult::BadArgument);
  EXPECT_EQ(callRedis(kCluster, {"REPLCONF"}, &result_buffer), WasmResult::BadArgument);
  // QUIT closes the connection after its single reply, which would otherwise look like any other
  // successful call while releasing a now-dead connection back to the pool as reusable.
  EXPECT_EQ(callRedis(kCluster, {"QUIT"}, &result_buffer), WasmResult::BadArgument);
}

TEST_F(RedisCallForeignTest, MultipleCallsOnSameContextHaveDistinctCallIdsAndDeliverInOrder) {
  std::string result_buffer1;
  ASSERT_EQ(callRedis(kCluster, {"GET", "key1"}, &result_buffer1), WasmResult::Ok);
  std::string result_buffer2;
  ASSERT_EQ(callRedis(kCluster, {"GET", "key2"}, &result_buffer2), WasmResult::Ok);

  envoy::source::extensions::common::wasm::RedisCallStartResult start_result1;
  ASSERT_TRUE(start_result1.ParseFromString(result_buffer1));
  envoy::source::extensions::common::wasm::RedisCallStartResult start_result2;
  ASSERT_TRUE(start_result2.ParseFromString(result_buffer2));
  EXPECT_NE(start_result1.call_id(), start_result2.call_id());

  // MockInstance's handles_/callbacks_ are FIFO (see test/mocks/tcp/mocks.cc), so these two calls
  // complete key1 then key2, in the same order they were registered -- and each delivers
  // directly, synchronously, as soon as it completes.
  thread_local_cluster_.tcp_conn_pool_.poolFailure(Tcp::ConnectionPool::PoolFailureReason::Timeout);
  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(delivered_call_id_, start_result1.call_id());

  thread_local_cluster_.tcp_conn_pool_.poolFailure(Tcp::ConnectionPool::PoolFailureReason::Timeout);
  EXPECT_EQ(delivery_count_, 2);
  EXPECT_EQ(delivered_call_id_, start_result2.call_id());
}

TEST_F(RedisCallForeignTest, NextCallIdSkipsZeroAndAvoidsCollisionsAcrossWrap) {
  // next_redis_call_id_ is a wrapping uint32_t counter (see redisCall()'s allocation loop);
  // starting it right at UINT32_MAX exercises both the reserved-zero skip and the
  // collision-avoidance check against a still-outstanding call_id (tracked in
  // redis_call_request_ -- the only source of collisions left now that delivery is direct and
  // immediate, rather than also having to dodge a separate queued-but-undrained state).
  context_->setNextRedisCallIdForTesting(std::numeric_limits<uint32_t>::max());

  std::string result_buffer1;
  ASSERT_EQ(callRedis(kCluster, {"GET", "key1"}, &result_buffer1), WasmResult::Ok);
  envoy::source::extensions::common::wasm::RedisCallStartResult start_result1;
  ASSERT_TRUE(start_result1.ParseFromString(result_buffer1));
  // The counter's max value is itself a valid id; only the post-wrap 0 is ever skipped.
  EXPECT_EQ(start_result1.call_id(), std::numeric_limits<uint32_t>::max());

  std::string result_buffer2;
  ASSERT_EQ(callRedis(kCluster, {"GET", "key2"}, &result_buffer2), WasmResult::Ok);
  envoy::source::extensions::common::wasm::RedisCallStartResult start_result2;
  ASSERT_TRUE(start_result2.ParseFromString(result_buffer2));
  // key1's call_id (UINT32_MAX) is still outstanding, so key2 lands on 1 (0 is always skipped).
  EXPECT_EQ(start_result2.call_id(), 1u);

  // Forcing the counter back to UINT32_MAX must skip it (key1, still outstanding) and skip 1
  // (key2, still outstanding) before landing on the first genuinely free id.
  context_->setNextRedisCallIdForTesting(std::numeric_limits<uint32_t>::max());
  std::string result_buffer3;
  ASSERT_EQ(callRedis(kCluster, {"GET", "key3"}, &result_buffer3), WasmResult::Ok);
  envoy::source::extensions::common::wasm::RedisCallStartResult start_result3;
  ASSERT_TRUE(start_result3.ParseFromString(result_buffer3));
  EXPECT_EQ(start_result3.call_id(), 2u);
}

TEST_F(RedisCallForeignTest, ContextDestroyedWhilePendingCancelsHandle) {
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer), WasmResult::Ok);

  EXPECT_CALL(thread_local_cluster_.tcp_conn_pool_.handles_.front(), cancel(_));

  context_.reset();

  // Like httpCall/grpcCall, ~Context()'s cancelOutstandingRedisCalls() cancels the outstanding
  // handle but delivers nothing to the guest -- see redis_call_null_vm_test.cc's
  // OutstandingConnectedCallDestroyedByContextTeardownClosesConnection for the same contract
  // exercised through a real loaded module.
  EXPECT_EQ(delivery_count_, 0);
}

TEST_F(RedisCallForeignTest, ContextDestroyedAfterPoolReadyClosesConnection) {
  std::string result_buffer;
  startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));

  context_.reset();

  // Silent cancellation: the connection is closed, but no result is delivered to the guest.
  EXPECT_EQ(delivery_count_, 0);
}

TEST_F(RedisCallForeignTest, ContextDestructionCloseReentrantlyInvokesOnEventButIsSafe) {
  // Mirrors TimeoutCloseReentrantlyInvokesOnEventButIsSafe below, but for
  // cancelOutstandingRedisCalls() (invoked from ~Context()) rather than onRedisCallTimeout():
  // close() synchronously re-enters onEvent()/deferredFailure() on the very handler that's being
  // torn down as part of destroying this Context. cancelOutstandingRedisCalls() disables the
  // timer, sets completing_, and nulls conn_data_ *before* calling close(), so the reentrant
  // onEvent() sees conn_data_ already null and returns immediately -- it never reaches
  // deferredFailure(), so no completion is ever posted through a Context that's mid-destruction.
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush))
      .WillOnce(testing::InvokeWithoutArgs([upstream_callbacks] {
        upstream_callbacks->onEvent(Network::ConnectionEvent::LocalClose);
      }));

  context_.reset();

  // Silent cancellation: the connection is closed, but no result is delivered to the guest, even
  // though close() synchronously fired a reentrant close event.
  EXPECT_EQ(delivery_count_, 0);
}

TEST_F(RedisCallForeignTest, TimeoutFiresBeforeConnectCancelsHandle) {
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer, /*timeout_millis=*/1000),
            WasmResult::Ok);

  EXPECT_CALL(thread_local_cluster_.tcp_conn_pool_.handles_.front(), cancel(_));

  EXPECT_EQ(delivery_count_, 0);

  simTime().advanceTimeAndRun(std::chrono::milliseconds(1000), *dispatcher_,
                              Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(lastDeliveredResult().status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
}

TEST_F(RedisCallForeignTest, TimeoutFiresAfterConnectClosesConnection) {
  std::string result_buffer;
  startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer, /*timeout_millis=*/1000);

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));

  simTime().advanceTimeAndRun(std::chrono::milliseconds(1000), *dispatcher_,
                              Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(lastDeliveredResult().status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
}

TEST_F(RedisCallForeignTest, TimeoutCloseReentrantlyInvokesOnEventButIsSafe) {
  // Network::ConnectionImpl::close() synchronously calls raiseEvent() (see
  // source/common/network/connection_impl.cc), which synchronously invokes every registered
  // Network::ConnectionCallbacks::onEvent() -- including *this* handler's own, since
  // onPoolReady() registered it via addUpstreamCallbacks(). Every other test in this file uses a
  // NiceMock<Network::MockClientConnection> whose close() is a no-op unless an action is
  // configured, so this reentrant call -- onRedisCallTimeout() calling close(), which
  // synchronously re-enters onEvent()/deferredFailure() on the very handler onRedisCallTimeout()
  // is itself in the middle of completing -- is never actually exercised elsewhere. Configure
  // close() here to behave like the real implementation, and confirm the result is still exactly
  // one Failure -- not a crash, and not a double-delivery: deferredFailure()'s reentrant
  // completion is only *posted*, so onRedisCallTimeout()'s own (synchronous, direct) call to
  // onRedisCallFailure() below it wins the race and erases the handler first; the reentrant
  // completion later finds nothing and no-ops.
  std::string result_buffer;
  auto* upstream_callbacks =
      startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer, /*timeout_millis=*/1000);
  ASSERT_NE(upstream_callbacks, nullptr);

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush))
      .WillOnce(testing::InvokeWithoutArgs([upstream_callbacks] {
        upstream_callbacks->onEvent(Network::ConnectionEvent::LocalClose);
      }));

  simTime().advanceTimeAndRun(std::chrono::milliseconds(1000), *dispatcher_,
                              Event::Dispatcher::RunType::NonBlock);

  // Exactly one result was ever delivered.
  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(lastDeliveredResult().status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
}

TEST_F(RedisCallForeignTest, PoolReadyWriteReentrantCloseIsSafe) {
  // onPoolReady() stores conn_data_ and registers *this* as the connection's UpstreamCallbacks
  // before calling write() -- so a close event raised synchronously out of write() (e.g. a
  // filter on the connection's write path closing it) would reenter onEvent()/deferredFailure()
  // on *this* handler while onPoolReady() is still on the call stack, before it returns. This is
  // safe for the same reason as TimeoutCloseReentrantlyInvokesOnEventButIsSafe above: onEvent()
  // already no-ops once conn_data_ is null (which deferredFailure() itself sets before posting,
  // so a second reentrant call can't post twice), and onPoolReady() touches no fields after
  // calling write(), so there's nothing left for it to do once write() returns. Prove it rather
  // than merely assert it, since every other test's write() is a no-op mock call.
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer), WasmResult::Ok);

  Tcp::ConnectionPool::UpstreamCallbacks* captured = nullptr;
  EXPECT_CALL(*thread_local_cluster_.tcp_conn_pool_.connection_data_, addUpstreamCallbacks(_))
      .WillOnce([&captured](Tcp::ConnectionPool::UpstreamCallbacks& cb) { captured = &cb; });
  EXPECT_CALL(connection_, write(_, false)).WillOnce(testing::InvokeWithoutArgs([&captured] {
    captured->onEvent(Network::ConnectionEvent::RemoteClose);
  }));
  thread_local_cluster_.tcp_conn_pool_.poolReady(connection_);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Exactly one result was ever delivered -- not a double-delivery from two posted completions.
  EXPECT_EQ(delivery_count_, 1);
  EXPECT_EQ(lastDeliveredResult().status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
}

TEST_F(RedisCallForeignTest, TimeoutDoesNotFireAfterEarlyCompletion) {
  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer, /*timeout_millis=*/1000),
            WasmResult::Ok);

  // Completes well before the 1000ms timeout; the handler (and its timer) is destroyed as part
  // of this, so the timer must not fire later and double-deliver a result.
  thread_local_cluster_.tcp_conn_pool_.poolFailure(
      Tcp::ConnectionPool::PoolFailureReason::RemoteConnectionFailure);
  EXPECT_EQ(delivery_count_, 1);

  simTime().advanceTimeAndRun(std::chrono::milliseconds(1000), *dispatcher_,
                              Event::Dispatcher::RunType::NonBlock);

  // Nothing new was delivered by a (nonexistent) timeout firing.
  EXPECT_EQ(delivery_count_, 1);
}

TEST_F(RedisCallForeignTest, TimerCannotFireBetweenDeferredSuccessPostAndItRunning) {
  // Unlike TimeoutDoesNotFireAfterEarlyCompletion above (where completion -- and so handler/timer
  // destruction -- happens synchronously), onRespValue only *posts* the real completion (see its
  // comment); there would otherwise be a window, between the reply being fully decoded and that
  // posted lambda actually running, where the handler is still present in redis_call_request_
  // with conn_data_ already null. If the timer fired in that window, onRedisCallTimeout would see
  // conn_data_ == nullptr and cancel_handle_ == nullptr, fall through to onRedisCallFailure, and
  // erase the handler with a bogus Failure before the real, already-decoded success ever gets
  // delivered -- so the real posted success lambda would later find nothing to deliver, silently
  // dropping the genuine reply. onRespValue disables the timer synchronously, before posting,
  // specifically to close this window regardless of how the real event loop would have ordered
  // the two. Simulate the worst case directly: fire the timeout in exactly that window, via the
  // test-only onRedisCallTimeoutForTesting() seam, before the posted completion runs.
  std::string result_buffer;
  auto* upstream_callbacks =
      startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer, /*timeout_millis=*/1000);
  ASSERT_NE(upstream_callbacks, nullptr);

  envoy::source::extensions::common::wasm::RedisCallStartResult start_result;
  ASSERT_TRUE(start_result.ParseFromString(result_buffer));

  auto reply = simpleStringReply("PONG");
  upstream_callbacks->onUpstreamData(reply, false); // Decodes synchronously; posts completion.

  // The window: conn_data_ is already null, but the posted success completion hasn't run yet.
  context_->onRedisCallTimeoutForTesting(start_result.call_id());

  // Flush the posted completion.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Only one result was ever delivered -- the real success, not a bogus timeout failure.
  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_THAT(redis_result.response(), testing::HasSubstr("PONG"));
}

TEST_F(RedisCallForeignTest, InvalidTimeoutIsRejected) {
  std::string result_buffer;
  // 0 is "no timeout", which redisCall() rejects -- see Context::redisCall(); it is not treated
  // as "wait forever".
  EXPECT_EQ(callRedis(kCluster, {"PING"}, &result_buffer, /*timeout_millis=*/0),
            WasmResult::BadArgument);
  // Over context.cc's kMaxRedisCallTimeoutMillis (5 minutes).
  EXPECT_EQ(callRedis(kCluster, {"PING"}, &result_buffer, /*timeout_millis=*/300001),
            WasmResult::BadArgument);
  EXPECT_EQ(callRedis(kCluster, {"PING"}, &result_buffer,
                      /*timeout_millis=*/std::numeric_limits<uint32_t>::max()),
            WasmResult::BadArgument);
}

TEST_F(RedisCallForeignTest, OversizedReplyIsReportedAsFailure) {
  // kMaxRedisResponseBytes (context.cc, 10 MiB) caps the RESP2-re-encoded reply size delivered
  // per result -- a reply over that cap must not be delivered as Ok with a giant payload.
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  CommonRedis::RespValue value;
  value.type(CommonRedis::RespType::BulkString);
  value.asString() = std::string(10 * 1024 * 1024 + 1, 'a'); // Just over the cap.
  ::Envoy::Buffer::OwnedImpl reply;
  CommonRedis::EncoderImpl().encode(value, reply);
  upstream_callbacks->onUpstreamData(reply, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
  EXPECT_TRUE(redis_result.response().empty());
}

TEST_F(RedisCallForeignTest, FragmentedOversizedReplyFailsBeforeExceedingCap) {
  // Unlike OversizedReplyIsReportedAsFailure above (one read, already over the cap once fully
  // decoded), this fragments the same kind of oversized reply across many reads that are each
  // individually well under kMaxRedisResponseBytes (10 MiB) -- regression coverage for
  // onUpstreamData() cumulatively tracking received_bytes_ across calls, rather than only
  // checking the current read's length. DecoderImpl buffers an in-progress value's bytes across
  // decode() calls (see its own "always consume all bytes" contract), so without that cumulative
  // tracking this reply would keep growing, unrejected, up to the codec's own much larger
  // kMaxBulkStringLength (512 MiB).
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "bigkey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  // Announce a reply far larger than the 10 MiB cap, then feed its body in 1 MiB chunks -- never
  // large enough on their own to trip a check that only looked at a single read's length.
  ::Envoy::Buffer::OwnedImpl header;
  header.add("$20000000\r\n");
  upstream_callbacks->onUpstreamData(header, false);

  constexpr size_t kChunkBytes = 1024 * 1024; // 1 MiB
  const std::string chunk_data(kChunkBytes, 'a');
  // 9 chunks (9 MiB) plus the 11-byte header stay under the 10 MiB cap; the 10th is what must
  // push the cumulative total over it.
  for (int i = 0; i < 9; ++i) {
    ::Envoy::Buffer::OwnedImpl body;
    body.add(chunk_data);
    upstream_callbacks->onUpstreamData(body, false);
  }

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));
  ::Envoy::Buffer::OwnedImpl final_chunk;
  final_chunk.add(chunk_data);
  upstream_callbacks->onUpstreamData(final_chunk, false);
  // The oversized-cumulative-read check calls onRedisCallFailure synchronously, but still goes
  // through finishRedisCall()/DeferAfterCallActions, so no extra flushing is needed beyond this.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(),
            envoy::source::extensions::common::wasm::RedisCallResult::Failure);
  EXPECT_TRUE(redis_result.response().empty());
}

TEST_F(RedisCallForeignTest, StreamContextDestructionCancelsHandle) {
  // Unlike the old shared-queue design (all redis_call state lived on rootContext()), state is
  // now per-Context like httpCall/grpcCall: destroying the Context that issued the call cancels
  // it via that Context's own ~Context()/cancelOutstandingRedisCalls() -- not root's -- silently,
  // with nothing delivered to either context.
  auto plugin_handle = std::make_shared<PluginHandle>(std::make_shared<WasmHandle>(wasm_), plugin_);
  auto stream_context = std::make_unique<Context>(wasm_.get(), context_->id(), plugin_handle);

  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer, 1000, stream_context.get()),
            WasmResult::Ok);

  EXPECT_CALL(thread_local_cluster_.tcp_conn_pool_.handles_.front(), cancel(_));
  stream_context.reset();

  EXPECT_EQ(delivery_count_, 0);
}

TEST_F(RedisCallForeignTest, StreamOnDestroyCancelsCallBeforeDeferredSuccessRuns) {
  // Regression test: onDestroy() tears down this stream Context's guest-side state (via
  // onDelete()) well before ~Context() would otherwise run cancelOutstandingRedisCalls() --
  // unlike httpCall/grpcCall, which are only ever issued from a root context that isn't torn
  // down per-stream. If a reply had already arrived and posted its completion via
  // dispatcher().post() (see RedisCallHandler::onRespValue()) before onDestroy() ran, that
  // posted completion must not run afterward: the guest-side context onDelete() just erased is
  // gone, and the null-VM trampoline (wasm_vm.cc's envoy_on_redis_call_result lambda) would
  // dereference it unchecked. onDestroy() now cancels outstanding calls and flips alive_ false
  // itself, so the posted completion no-ops when it finally runs.
  auto plugin_handle = std::make_shared<PluginHandle>(std::make_shared<WasmHandle>(wasm_), plugin_);
  auto stream_context = std::make_unique<Context>(wasm_.get(), context_->id(), plugin_handle);
  stream_context->onCreate();

  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer, 1000, stream_context.get()),
            WasmResult::Ok);
  Tcp::ConnectionPool::UpstreamCallbacks* captured = nullptr;
  EXPECT_CALL(*thread_local_cluster_.tcp_conn_pool_.connection_data_, addUpstreamCallbacks(_))
      .WillOnce([&captured](Tcp::ConnectionPool::UpstreamCallbacks& cb) { captured = &cb; });
  EXPECT_CALL(connection_, write(_, false));
  thread_local_cluster_.tcp_conn_pool_.poolReady(connection_);
  ASSERT_NE(captured, nullptr);

  // The reply arrives and onRespValue() posts its completion, but the post hasn't run yet.
  // onUpstreamData() releases conn_data_ once decode() returns with completing_ set (see its
  // comment) -- the connection goes back to the pool normally, it is not closed -- so by the
  // time onDestroy() runs below, cancelOutstandingRedisCalls() has nothing left to cancel; the
  // only thing left for it to do is flip alive_ false so the already-posted completion no-ops.
  auto reply = simpleStringReply("PONG");
  captured->onUpstreamData(reply, false);

  stream_context->onDestroy();

  // Flush the posted completion with stream_context still alive (not yet destructed): this is
  // exactly the onDestroy()-to-~Context() window the fix needs to survive. It must see alive_ ==
  // false (set by onDestroy()) and no-op, rather than delivering through the guest-side context
  // onDestroy()'s onDelete() already erased.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(delivery_count_, 0);

  stream_context.reset();
}

TEST_F(RedisCallForeignTest, StreamOnDestroyDisarmsPendingTimerBeforeContextDestruction) {
  // Companion to the test above, but for the cancel_handle_ (pre-connect) branch of
  // cancelOutstandingRedisCalls(): that branch used to leave handler.timer_ armed and
  // completing_ false, unlike the conn_data_ branch. If stream_context survives past onDestroy()
  // (not yet destructed) and the timer fires in that window, it must not reach finishRedisCall()
  // through the already guest-torn-down context.
  auto plugin_handle = std::make_shared<PluginHandle>(std::make_shared<WasmHandle>(wasm_), plugin_);
  auto stream_context = std::make_unique<Context>(wasm_.get(), context_->id(), plugin_handle);
  stream_context->onCreate();

  std::string result_buffer;
  ASSERT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer, /*timeout_millis=*/1000,
                      stream_context.get()),
            WasmResult::Ok);

  // Still pre-connect: cancelOutstandingRedisCalls() below takes the cancel_handle_ branch.
  EXPECT_CALL(thread_local_cluster_.tcp_conn_pool_.handles_.front(), cancel(_));
  stream_context->onDestroy();

  // With stream_context still alive (not yet destructed), advance past the original timeout and
  // run the dispatcher: the timer must have been disabled by onDestroy()'s
  // cancelOutstandingRedisCalls(), so onRedisCallTimeout() must not fire and nothing is
  // delivered.
  simTime().advanceTimeAndRun(std::chrono::milliseconds(1000), *dispatcher_,
                              Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(delivery_count_, 0);

  stream_context.reset();
}

TEST_F(RedisCallForeignTest, RedisCallAfterOnDestroyIsRejected) {
  // A redis_call issued reentrantly from onDone()/onLog()/onDelete() (all invoked by onDestroy()
  // itself) -- or from any guest code racing destruction -- must be rejected outright: there is
  // nothing left to deliver it to.
  auto plugin_handle = std::make_shared<PluginHandle>(std::make_shared<WasmHandle>(wasm_), plugin_);
  auto stream_context = std::make_unique<Context>(wasm_.get(), context_->id(), plugin_handle);
  stream_context->onCreate();
  stream_context->onDestroy();

  std::string result_buffer;
  EXPECT_EQ(callRedis(kCluster, {"GET", "mykey"}, &result_buffer, 1000, stream_context.get()),
            WasmResult::BrokenConnection);
}

TEST_F(RedisCallForeignTest, SecondReplyInSameReadClosesConnectionButDeliversFirstResult) {
  // Two complete RESP2 replies arriving back-to-back in a single read: DecoderImpl::decode()
  // parses both and invokes RedisCallHandler::onRespValue() twice within this one
  // onUpstreamData() call (see its comment). A single command must have exactly one reply, so
  // the peer sending a second, unsolicited one means the connection can no longer be trusted for
  // reuse -- it must be closed rather than released back to the pool as healthy -- while the
  // legitimate first result is still delivered exactly once.
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  auto first_reply = simpleStringReply("PONG");
  auto second_reply = simpleStringReply("UNSOLICITED");
  ::Envoy::Buffer::OwnedImpl two_replies;
  two_replies.add(first_reply.toString());
  two_replies.add(second_reply.toString());

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));
  upstream_callbacks->onUpstreamData(two_replies, false);
  // onRespValue defers completion via dispatcher().post(); flush it.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // The second, unsolicited value was never delivered -- not silently delivered later as if it
  // were some other call's result.
  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_THAT(redis_result.response(), testing::HasSubstr("PONG"));
}

TEST_F(RedisCallForeignTest, ClosesConnectionWhenSecondReplyIsOnlyPartial) {
  // Unlike SecondReplyInSameReadClosesConnectionButDeliversFirstResult above (second reply fully
  // decoded), this leaves the second, unsolicited reply incomplete -- decode() consumes its bytes
  // into the decoder's internal buffering state without ever calling onRespValue() a second time,
  // so completing_ and conn_data_ alone look identical to a genuinely clean single-reply read.
  // Regression coverage for onUpstreamData() checking decoder_->hasBufferedData() before
  // releasing the connection back to the pool as healthy.
  std::string result_buffer;
  auto* upstream_callbacks = startCallAndConnect(kCluster, {"GET", "mykey"}, &result_buffer);
  ASSERT_NE(upstream_callbacks, nullptr);

  // A complete reply ("+PONG\r\n") immediately followed, in the same read, by the start of a
  // second, unsolicited reply that never finishes ("$5\r\nHel" -- a 5-byte bulk string with only
  // 3 body bytes delivered).
  auto reply = simpleStringReply("PONG");
  reply.add("$5\r\nHel");

  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush));
  upstream_callbacks->onUpstreamData(reply, false);
  // onRespValue defers completion via dispatcher().post(); flush it.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_EQ(delivery_count_, 1);
  auto redis_result = lastDeliveredResult();
  EXPECT_EQ(redis_result.status(), envoy::source::extensions::common::wasm::RedisCallResult::Ok);
  EXPECT_THAT(redis_result.response(), testing::HasSubstr("PONG"));
}

TEST_F(RedisCallForeignTest, MalformedArgumentBytesAreBadArgument) {
  // Exercises registerRedisCallForeignFunction's RedisCallArguments::ParseFromString() failure
  // branch itself (foreign.cc) -- every other BadArgument test in this file calls through
  // callRedis(), which always serializes well-formed RedisCallArguments bytes and so only ever
  // reaches the semantic validation inside Context::redisCall().
  std::string result_buffer;
  auto function = proxy_wasm::getForeignFunction("redis_call");
  // An unterminated varint (continuation bit set throughout) is guaranteed-malformed protobuf; it
  // stands in for any wire corruption that could reach this foreign function.
  const std::string malformed_arguments(11, '\xFF');
  auto result = function(*wasm_, malformed_arguments, [&result_buffer](size_t size) -> void* {
    result_buffer.resize(size);
    return result_buffer.data();
  });
  EXPECT_EQ(result, WasmResult::BadArgument);
  EXPECT_TRUE(result_buffer.empty());
}

TEST(RedisCallBufferToStringForTestingTest, CoversAllBackingStores) {
  // Buffer::toStringForTesting() (context.h) has three backing stores. finishRedisCall() only
  // ever exercises the absl::string_view/data_ fallback (via buffer_.set(serialized)); the other
  // two -- a real Envoy::Buffer::Instance*, and heap-owned bytes, both used elsewhere by
  // Context::getBuffer()/onResolveDns() -- are exercised directly here instead.
  Buffer buffer;

  Envoy::Buffer::OwnedImpl instance_data("instance-backed");
  buffer.set(&instance_data);
  EXPECT_EQ(buffer.toStringForTesting(), "instance-backed");

  constexpr absl::string_view kOwned = "owned-backed";
  auto owned_data = std::make_unique<char[]>(kOwned.size());
  for (size_t i = 0; i < kOwned.size(); ++i) {
    owned_data[i] = kOwned[i];
  }
  buffer.set(std::move(owned_data), static_cast<uint32_t>(kOwned.size()));
  EXPECT_EQ(buffer.toStringForTesting(), "owned-backed");

  buffer.set(absl::string_view("view-backed"));
  EXPECT_EQ(buffer.toStringForTesting(), "view-backed");
}

TEST(RedisCallArgumentsProtoTest, CommandArgsRoundTripSupportsIndexedAccess) {
  // command_args is the only repeated field among this directory's protos; foreign.cc only ever
  // reads it back via iteration (RedisCallArguments::command_args().begin()/.end()). Exercise the
  // indexed/size accessors too, since a caller serializing a RedisCallArguments is reasonably
  // expected to be able to inspect it the same way.
  envoy::source::extensions::common::wasm::RedisCallArguments args;
  args.set_cluster("redis_cluster");
  args.add_command_args("SET");
  args.add_command_args("mykey");
  args.set_timeout_millis(500);

  std::string serialized;
  ASSERT_TRUE(args.SerializeToString(&serialized));

  envoy::source::extensions::common::wasm::RedisCallArguments parsed;
  ASSERT_TRUE(parsed.ParseFromString(serialized));
  ASSERT_EQ(parsed.command_args_size(), 2);
  EXPECT_EQ(parsed.command_args(0), "SET");
  EXPECT_EQ(parsed.command_args(1), "mykey");
  EXPECT_EQ(parsed.cluster(), "redis_cluster");
  EXPECT_EQ(parsed.timeout_millis(), 500);
}

} // namespace Wasm
} // namespace Common
} // namespace Extensions
} // namespace Envoy
