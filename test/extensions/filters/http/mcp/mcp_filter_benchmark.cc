// Benchmarks for MCP filter per-stream memory retention and request-parsing throughput.
//
// Run with:
//   bazel run -c opt //test/extensions/filters/http/mcp:mcp_filter_benchmark

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/extensions/filters/http/mcp/v3/mcp.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/memory/stats.h"
#include "source/extensions/filters/http/mcp/mcp_filter.h"

#include "test/benchmark/main.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/server/factory_context.h"

#include "absl/strings/string_view.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Mcp {
namespace {

constexpr size_t kDefaultChunkSize = 16 * 1024;

// Shared lightweight mock environment so per-stream measurements capture only
// McpFilter allocations rather than per-stream gmock overhead.
class McpBenchmarkEnv {
public:
  explicit McpBenchmarkEnv(const envoy::extensions::filters::http::mcp::v3::Mcp& proto_config)
      : config_(
            std::make_shared<McpFilterConfig>(proto_config, "bench.", factory_context_.scope())) {
    ON_CALL(decoder_callbacks_, bufferLimit()).WillByDefault(testing::Return(64 * 1024 * 1024));
    ON_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(testing::_, testing::_))
        .WillByDefault(testing::Return());
    ON_CALL(decoder_callbacks_,
            sendLocalReply(testing::_, testing::_, testing::_, testing::_, testing::_))
        .WillByDefault(testing::Return());
  }

  // Creates a new McpFilter wired to the shared callbacks.
  std::unique_ptr<McpFilter> createFilter() {
    auto filter = std::make_unique<McpFilter>(config_);
    filter->setDecoderFilterCallbacks(decoder_callbacks_);
    return filter;
  }

private:
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  McpFilterConfigSharedPtr config_;
  testing::NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
};

// Returns a valid MCP tools/call JSON-RPC request containing a string value of `value_bytes`.
std::string buildToolsCallPayload(size_t value_bytes) {
  std::string payload;
  payload.reserve(value_bytes + 128);
  payload += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"arguments":{"data":")";
  payload.append(value_bytes, 'a');
  payload += R"("},"name":"benchmark_tool"}})";
  return payload;
}

// Returns an invalid JSON payload that contains a large valid string field before a syntax error,
// exercising sendErrorReply() after the parser has grown its internal string storage.
std::string buildInvalidJsonPayload(size_t value_bytes) {
  std::string payload;
  payload.reserve(value_bytes + 128);
  payload += R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"arguments":{"data":")";
  payload.append(value_bytes, 'a');
  payload += R"("},{{invalid)";
  return payload;
}

// Returns an MCP 2026-07-28 tasks/get request missing params._meta, triggering
// sendJsonRpcErrorReply() after parsing a large payload.
std::string buildMissingMetaPayload(size_t value_bytes) {
  std::string payload;
  payload.reserve(value_bytes + 160);
  payload += R"({"jsonrpc":"2.0","id":"req-42","method":"tasks/get","params":{"blob":")";
  payload.append(value_bytes, 'a');
  payload += R"(","taskId":"task-123"}})";
  return payload;
}

// Streams `payload` into `filter.decodeData()` in `chunk_size` slices.
Http::FilterDataStatus feedInChunks(McpFilter& filter, absl::string_view payload, size_t chunk_size,
                                    bool end_stream) {
  Http::FilterDataStatus status = Http::FilterDataStatus::Continue;
  for (size_t offset = 0; offset < payload.size(); offset += chunk_size) {
    const size_t len = std::min(chunk_size, payload.size() - offset);
    const bool is_last = end_stream && (offset + len == payload.size());
    Buffer::OwnedImpl chunk(payload.substr(offset, len));
    status = filter.decodeData(chunk, is_last);
    if (status == Http::FilterDataStatus::StopIterationNoBuffer) {
      return status;
    }
  }
  return status;
}

// Safely computes non-negative memory delta in bytes.
uint64_t memoryDelta(uint64_t before, uint64_t after) {
  return after > before ? after - before : 0;
}

// Returns standard MCP POST headers.
Http::TestRequestHeaderMapImpl makePostHeaders() {
  return Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                        {"content-type", "application/json"},
                                        {"accept", "application/json"},
                                        {"accept", "text/event-stream"}};
}

// Measures live heap retained across N concurrent in-flight MCP streams that have finished
// parsing their request body and are awaiting upstream responses.
void bmRetainedMemoryInFlightStreams(::benchmark::State& state) {
  size_t payload_bytes = static_cast<size_t>(state.range(0));
  size_t concurrent_streams = static_cast<size_t>(state.range(1));
  if (Envoy::benchmark::skipExpensiveBenchmarks()) {
    payload_bytes = std::min<size_t>(payload_bytes, 4096);
    concurrent_streams = std::min<size_t>(concurrent_streams, 4);
  }

  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_request_body_size()->set_value(0);
  McpBenchmarkEnv env(proto_config);
  auto headers = makePostHeaders();
  const std::string payload = buildToolsCallPayload(payload_bytes);

  // Warm up static singletons and allocator caches before sampling heap stats.
  {
    auto warmup = env.createFilter();
    warmup->decodeHeaders(headers, false);
    feedInChunks(*warmup, payload, kDefaultChunkSize, true);
  }

  uint64_t last_retained = 0;
  uint64_t last_peak = 0;

  for (auto _ : state) { // NOLINT(clang-analyzer-deadcode.DeadStores)
    state.PauseTiming();
    std::vector<std::unique_ptr<McpFilter>> active_streams;
    active_streams.reserve(concurrent_streams);
    const uint64_t start_mem = Memory::Stats::totalCurrentlyAllocated();
    uint64_t peak_mem = start_mem;
    state.ResumeTiming();

    for (size_t i = 0; i < concurrent_streams; ++i) {
      auto filter = env.createFilter();
      filter->decodeHeaders(headers, false);
      auto status = feedInChunks(*filter, payload, kDefaultChunkSize, true);
      ::benchmark::DoNotOptimize(status);
      active_streams.push_back(std::move(filter));
      peak_mem = std::max(peak_mem, Memory::Stats::totalCurrentlyAllocated());
    }

    state.PauseTiming();
    const uint64_t end_mem = Memory::Stats::totalCurrentlyAllocated();
    last_retained = memoryDelta(start_mem, end_mem);
    last_peak = memoryDelta(start_mem, peak_mem);
    active_streams.clear();
    state.ResumeTiming();
  }

  state.counters["retained_bytes"] = static_cast<double>(last_retained);
  state.counters["retained_bytes_per_stream"] =
      static_cast<double>(last_retained) / static_cast<double>(concurrent_streams);
  state.counters["peak_bytes"] = static_cast<double>(last_peak);
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                          static_cast<int64_t>(concurrent_streams) *
                          static_cast<int64_t>(payload.size()));
}
BENCHMARK(bmRetainedMemoryInFlightStreams)
    ->ArgNames({"payload_bytes", "concurrent_streams"})
    ->Args({1024, 64})
    ->Args({16384, 64})
    ->Args({65536, 64})
    ->Args({262144, 64})
    ->Args({1048576, 64})
    ->Args({262144, 1})
    ->Args({262144, 16})
    ->Args({262144, 256})
    ->Args({1048576, 1})
    ->Args({1048576, 16})
    ->Args({1048576, 256})
    ->Unit(::benchmark::kMillisecond);

// Measures live heap retained after error-reply paths:
// error_mode = 0 exercises sendErrorReply() (invalid JSON);
// error_mode = 1 exercises sendJsonRpcErrorReply() (missing params._meta in 2026-07-28).
void bmRetainedMemoryErrorReplies(::benchmark::State& state) {
  size_t payload_bytes = static_cast<size_t>(state.range(0));
  const int64_t error_mode = state.range(1);
  size_t concurrent_streams = 64;
  if (Envoy::benchmark::skipExpensiveBenchmarks()) {
    payload_bytes = std::min<size_t>(payload_bytes, 4096);
    concurrent_streams = 4;
  }

  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_request_body_size()->set_value(0);
  if (error_mode == 1) {
    proto_config.mutable_max_supported_protocol_version()->set_value("2026-07-28");
  }
  McpBenchmarkEnv env(proto_config);

  Http::TestRequestHeaderMapImpl headers = makePostHeaders();
  if (error_mode == 1) {
    headers.addCopy(Http::LowerCaseString("mcp-protocol-version"), "2026-07-28");
    headers.addCopy(Http::LowerCaseString("mcp-method"), "tasks/get");
    headers.addCopy(Http::LowerCaseString("mcp-name"), "task-123");
  }

  const std::string payload = (error_mode == 0) ? buildInvalidJsonPayload(payload_bytes)
                                                : buildMissingMetaPayload(payload_bytes);

  {
    auto warmup = env.createFilter();
    warmup->decodeHeaders(headers, false);
    feedInChunks(*warmup, payload, kDefaultChunkSize, true);
  }

  uint64_t last_retained = 0;
  for (auto _ : state) { // NOLINT(clang-analyzer-deadcode.DeadStores)
    state.PauseTiming();
    std::vector<std::unique_ptr<McpFilter>> active_streams;
    active_streams.reserve(concurrent_streams);
    const uint64_t start_mem = Memory::Stats::totalCurrentlyAllocated();
    state.ResumeTiming();

    for (size_t i = 0; i < concurrent_streams; ++i) {
      auto filter = env.createFilter();
      filter->decodeHeaders(headers, false);
      auto status = feedInChunks(*filter, payload, kDefaultChunkSize, true);
      ::benchmark::DoNotOptimize(status);
      active_streams.push_back(std::move(filter));
    }

    state.PauseTiming();
    const uint64_t end_mem = Memory::Stats::totalCurrentlyAllocated();
    last_retained = memoryDelta(start_mem, end_mem);
    active_streams.clear();
    state.ResumeTiming();
  }

  state.counters["retained_bytes"] = static_cast<double>(last_retained);
  state.counters["retained_bytes_per_stream"] =
      static_cast<double>(last_retained) / static_cast<double>(concurrent_streams);
}
BENCHMARK(bmRetainedMemoryErrorReplies)
    ->ArgNames({"payload_bytes", "error_mode"})
    ->Args({16384, 0})
    ->Args({65536, 0})
    ->Args({262144, 0})
    ->Args({1048576, 0})
    ->Args({16384, 1})
    ->Args({65536, 1})
    ->Args({262144, 1})
    ->Args({1048576, 1})
    ->Unit(::benchmark::kMillisecond);

// Measures trailing-chunk forwarding cost and retained heap after early termination completes.
void bmTrailingChunksAfterCompletion(::benchmark::State& state) {
  size_t trailing_chunks = static_cast<size_t>(state.range(0));
  const size_t chunk_bytes = static_cast<size_t>(state.range(1));
  if (Envoy::benchmark::skipExpensiveBenchmarks()) {
    trailing_chunks = std::min<size_t>(trailing_chunks, 4);
  }

  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::PASS_THROUGH);
  proto_config.set_early_terminate_when_routable(true);
  proto_config.mutable_max_request_body_size()->set_value(0);
  McpBenchmarkEnv env(proto_config);

  auto headers = makePostHeaders();
  const std::string prefix =
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"tool_a","arguments":{"blob":")";
  const std::string tail_chunk(chunk_bytes, 'x');
  const std::string closing = R"("}}})";

  // Warm up once before sampling.
  {
    auto warmup = env.createFilter();
    warmup->decodeHeaders(headers, false);
    Buffer::OwnedImpl p(prefix);
    warmup->decodeData(p, false);
  }

  uint64_t retained_after_chunks = 0;
  for (auto _ : state) { // NOLINT(clang-analyzer-deadcode.DeadStores)
    state.PauseTiming();
    const uint64_t start_mem = Memory::Stats::totalCurrentlyAllocated();
    auto filter = env.createFilter();
    filter->decodeHeaders(headers, false);
    {
      Buffer::OwnedImpl prefix_buf(prefix);
      filter->decodeData(prefix_buf, false);
    }
    state.ResumeTiming();

    for (size_t i = 0; i < trailing_chunks; ++i) {
      Buffer::OwnedImpl chunk(tail_chunk);
      auto status = filter->decodeData(chunk, false);
      ::benchmark::DoNotOptimize(status);
    }
    {
      Buffer::OwnedImpl end_buf(closing);
      auto end_status = filter->decodeData(end_buf, true);
      ::benchmark::DoNotOptimize(end_status);
    }

    state.PauseTiming();
    retained_after_chunks = memoryDelta(start_mem, Memory::Stats::totalCurrentlyAllocated());
    filter.reset();
    state.ResumeTiming();
  }

  state.counters["retained_bytes_per_stream"] = static_cast<double>(retained_after_chunks);
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                          static_cast<int64_t>(trailing_chunks * chunk_bytes + closing.size()));
}
BENCHMARK(bmTrailingChunksAfterCompletion)
    ->ArgNames({"trailing_chunks", "chunk_bytes"})
    ->Args({16, 4096})
    ->Args({64, 4096})
    ->Args({256, 4096})
    ->Unit(::benchmark::kMicrosecond);

// Measures single-stream sequential request parse latency and throughput across payload sizes.
void bmRequestParseThroughput(::benchmark::State& state) {
  size_t payload_bytes = static_cast<size_t>(state.range(0));
  if (Envoy::benchmark::skipExpensiveBenchmarks()) {
    payload_bytes = std::min<size_t>(payload_bytes, 4096);
  }

  envoy::extensions::filters::http::mcp::v3::Mcp proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::mcp::v3::Mcp::REJECT_NO_MCP);
  proto_config.mutable_max_request_body_size()->set_value(0);
  McpBenchmarkEnv env(proto_config);
  auto headers = makePostHeaders();
  const std::string payload = buildToolsCallPayload(payload_bytes);

  for (auto _ : state) { // NOLINT(clang-analyzer-deadcode.DeadStores)
    auto filter = env.createFilter();
    filter->decodeHeaders(headers, false);
    auto status = feedInChunks(*filter, payload, kDefaultChunkSize, true);
    ::benchmark::DoNotOptimize(status);
  }

  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                          static_cast<int64_t>(payload.size()));
}
BENCHMARK(bmRequestParseThroughput)
    ->ArgName("payload_bytes")
    ->Arg(1024)
    ->Arg(16384)
    ->Arg(65536)
    ->Arg(262144)
    ->Arg(1048576)
    ->Unit(::benchmark::kMicrosecond);

} // namespace
} // namespace Mcp
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
