#pragma once

#include <cstdint>

#include "envoy/http/async_client.h"
#include "envoy/http/message.h"

#include "source/common/coroutine/http_client.h"
#include "source/common/coroutine/task.h"

#include "absl/status/statusor.h"

namespace Envoy {
namespace Coroutine {
namespace Http {

// Helpers that buffer a full HTTP request or response. They use only the public API of the
// streaming handles in `http_client.h`.
//
// Example:
//
//   ASSIGN_OR_CO_RETURN(auto response, co_await request(client, std::move(message), options));
//
// Both helpers return `absl::ResourceExhaustedError` when the response body exceeds the size
// limit. All other errors follow the mapping in `http_client.h`.

// Default maximum buffered response body size (32 MiB). This matches `AsyncClientImpl`'s default
// limit, but does not read the `http.async_response_buffer_limit` runtime key.
constexpr uint64_t kDefaultMaxResponseBodySize = 32 * 1024 * 1024;

/**
 * Buffers the full response (headers, body, and trailers) and consumes `reader`.
 *
 * Suspends until the response completes, the stream resets, the body exceeds `max_body_size`, or
 * the coroutine is cancelled. If the body exceeds `max_body_size`, this function resets the stream
 * and returns `absl::ResourceExhaustedError`. Destroying the returned task before awaiting it
 * resets the underlying stream.
 *
 * This function checks the size as it takes each chunk from the reader. Chunks that arrive before
 * the returned task starts wait in the stream's queue, and receive-side backpressure (see
 * `start()`) is the only bound on that queue.
 *
 * @param reader reader of a started stream.
 * @param max_body_size maximum buffered response body size in bytes.
 * @return the buffered response, `absl::ResourceExhaustedError` if the body exceeds
 *         `max_body_size`, `absl::AbortedError` on stream reset, or `absl::CancelledError` if
 *         the coroutine is cancelled.
 */
Task<absl::StatusOr<Envoy::Http::ResponseMessagePtr>>
getFullResponse(ResponseHeadersReader reader, uint64_t max_body_size = kDefaultMaxResponseBodySize);

/**
 * Sends a complete HTTP request and awaits the buffered response.
 *
 * Convenience wrapper around `start()`, the request senders, and `getFullResponse()`. Because
 * `Task` starts lazily, this function does not send the request until the caller awaits the
 * returned task. The caller must keep `async_client` and any non-owning pointers inside `options`
 * (such as `parent_context` or spans) alive until the returned task begins executing.
 *
 * This function copies the request headers and trailers, because `RequestMessage` cannot release
 * them. It moves the request body.
 *
 * A non-empty request body waits for write backpressure, like `RequestDataSender::sendData()`.
 * `options.timeout` starts only after the request is fully sent, so callers must bound that wait
 * via coroutine cancellation.
 *
 * Because this wraps `AsyncClient::start()`, options handled only by `AsyncClient::send()` (such
 * as `parent_span_`, `child_span_name_`, `sampled_`, `discard_response_body`, and `context_`) are
 * ignored. Request body buffering for retries uses `options.buffer_limit_` (default 64 KiB in
 * `AsyncClientImpl`), not `options.buffer_body_for_retry`. Router local replies (such as 503 or
 * 504) return `absl::OkStatus()` with the HTTP error status code in the response headers. Callers
 * that need `StreamInfo` (including on errors) should use `start()` with `Stream::stream_info` and
 * `getFullResponse()`.
 *
 * @param async_client client used to start the underlying stream.
 * @param request complete HTTP request headers, body, and optional trailers.
 * @param options stream configuration such as timeout, retry policy, and buffer limit.
 * @param max_response_body_size maximum buffered response body size in bytes.
 * @return the buffered response, `absl::InvalidArgumentError` if `request` is `nullptr` or stream
 *         creation fails, `absl::ResourceExhaustedError` if the response body exceeds
 *         `max_response_body_size`, `absl::AbortedError` on stream reset, or `absl::CancelledError`
 *         if the coroutine is cancelled.
 */
Task<absl::StatusOr<Envoy::Http::ResponseMessagePtr>>
request(Envoy::Http::AsyncClient& async_client, Envoy::Http::RequestMessagePtr request,
        Envoy::Http::AsyncClient::StreamOptions options,
        uint64_t max_response_body_size = kDefaultMaxResponseBodySize);

} // namespace Http
} // namespace Coroutine
} // namespace Envoy
