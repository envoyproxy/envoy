#pragma once

#include <cstdint>
#include <memory>

#include "envoy/buffer/buffer.h"
#include "envoy/http/async_client.h"
#include "envoy/stream_info/stream_info.h"

#include "source/common/coroutine/task.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace Envoy {
namespace Http {
namespace Coro {

// Coroutine-based wrappers around `Http::AsyncClient`.
//
// All functions and handle methods must run on the dispatcher thread that owns the underlying
// `Http::AsyncClient`.
//
// Error mapping:
// - Stream reset -> `absl::AbortedError`
// - Response body exceeding the configured size limit in `getFullResponse()` / `request()` ->
//   `absl::ResourceExhaustedError`
// - Coroutine cancellation -> `absl::CancelledError`

// Default maximum buffered response body size (32 MiB), matching `Http::AsyncClientImpl`.
constexpr uint64_t kDefaultMaxResponseBodySize = 32 * 1024 * 1024;

class StreamState;
using StreamStatePtr = std::shared_ptr<StreamState>;

/**
 * Move-only RAII handle for streaming response body chunks and trailers from an HTTP stream.
 *
 * Destroying this reader before the response completes resets the underlying stream. Once the
 * response finishes (for example, after `getData()` returns `nullptr` or on a header-only
 * response), destroying this reader is a no-op.
 */
class ResponseDataReader {
public:
  ResponseDataReader(const ResponseDataReader&) = delete;
  ResponseDataReader& operator=(const ResponseDataReader&) = delete;
  ResponseDataReader(ResponseDataReader&&) noexcept = default;
  // Resets any unfinished stream owned by `*this` before taking ownership from `other`.
  ResponseDataReader& operator=(ResponseDataReader&& other) noexcept;

  // Resets the underlying stream if the response has not completed yet.
  ~ResponseDataReader();

  /**
   * Awaits the next response body chunk.
   *
   * Returns `nullptr` once the response body ends (including for header-only responses). Callers
   * must not invoke this concurrently from multiple coroutines on the same reader.
   *
   * @return the next body chunk, `nullptr` on EOF, `absl::AbortedError` on stream reset, or
   *         `absl::CancelledError` if the coroutine is cancelled.
   */
  Coroutine::Task<absl::StatusOr<Buffer::InstancePtr>> getData();

  /**
   * Discards any remaining response body data, awaits response trailers, and consumes this reader.
   *
   * Destroying the returned task before awaiting it resets the underlying stream if the response
   * has not completed yet.
   *
   * @return the response trailers, `nullptr` if no trailers arrived, `absl::AbortedError` on
   *         stream reset, or `absl::CancelledError` if the coroutine is cancelled.
   */
  Coroutine::Task<absl::StatusOr<ResponseTrailerMapPtr>> getTrailers() && {
    // Move the reader into the coroutine frame so dropping an unawaited task still resets the
    // stream.
    return getTrailersImpl(std::move(*this));
  }

private:
  friend class ResponseHeadersReader;
  friend class StreamState;

  explicit ResponseDataReader(StreamStatePtr state);
  static Coroutine::Task<absl::StatusOr<ResponseTrailerMapPtr>> getTrailersImpl(ResponseDataReader);

  StreamStatePtr state_;
};

/**
 * Move-only RAII handle for awaiting response headers on a full-duplex HTTP stream.
 *
 * Destroying this reader before `getHeaders()` or `getFullResponse()` completes resets the
 * underlying stream.
 */
class ResponseHeadersReader {
public:
  ResponseHeadersReader(const ResponseHeadersReader&) = delete;
  ResponseHeadersReader& operator=(const ResponseHeadersReader&) = delete;
  ResponseHeadersReader(ResponseHeadersReader&&) noexcept = default;
  // Resets any unfinished stream owned by `*this` before taking ownership from `other`.
  ResponseHeadersReader& operator=(ResponseHeadersReader&& other) noexcept;

  // Resets the underlying stream if the caller has not consumed this reader via `getHeaders()` or
  // `getFullResponse()`.
  ~ResponseHeadersReader();

  struct ResponseHeaders {
    ResponseHeaderMapPtr headers;
    ResponseDataReader reader;
  };

  /**
   * Awaits the response headers and consumes this reader.
   *
   * Suspends until response headers arrive, the stream resets, or the coroutine is cancelled.
   * Destroying the returned task before awaiting it resets the underlying stream.
   *
   * @return the response headers paired with a `ResponseDataReader`, `absl::AbortedError` on
   *         stream reset, or `absl::CancelledError` if the coroutine is cancelled.
   */
  Coroutine::Task<absl::StatusOr<ResponseHeaders>> getHeaders() && {
    // Move the reader into the coroutine frame so dropping an unawaited task still resets the
    // stream.
    return getHeadersImpl(std::move(*this));
  }

  /**
   * Buffers the full response (headers, body, and trailers) and consumes this reader.
   *
   * Suspends until the response completes, the stream resets, the body exceeds `max_body_size`, or
   * the coroutine is cancelled. If the body exceeds `max_body_size`, this method resets the stream
   * and returns `absl::ResourceExhaustedError`. Destroying the returned task before awaiting it
   * resets the underlying stream.
   *
   * @param max_body_size maximum buffered response body size in bytes.
   * @return the buffered response, `absl::ResourceExhaustedError` if the body exceeds
   *         `max_body_size`, `absl::AbortedError` on stream reset, or `absl::CancelledError` if
   *         the coroutine is cancelled.
   */
  Coroutine::Task<absl::StatusOr<ResponseMessagePtr>>
  getFullResponse(uint64_t max_body_size = kDefaultMaxResponseBodySize) && {
    // Move the reader into the coroutine frame so dropping an unawaited task still resets the
    // stream.
    return getFullResponseImpl(std::move(*this), max_body_size);
  }

private:
  friend class StreamState;

  explicit ResponseHeadersReader(StreamStatePtr state);
  static Coroutine::Task<absl::StatusOr<ResponseHeaders>> getHeadersImpl(ResponseHeadersReader);
  static Coroutine::Task<absl::StatusOr<ResponseMessagePtr>>
  getFullResponseImpl(ResponseHeadersReader, uint64_t max_body_size);

  StreamStatePtr state_;
};

/**
 * Move-only RAII handle for streaming request body chunks and trailers on an HTTP stream.
 *
 * Callers must end the request stream by calling `sendFinalData()` or `sendTrailers()`. Destroying
 * an unfinished sender resets the underlying stream.
 */
class RequestDataSender {
public:
  RequestDataSender(const RequestDataSender&) = delete;
  RequestDataSender& operator=(const RequestDataSender&) = delete;
  RequestDataSender(RequestDataSender&&) noexcept = default;
  // Resets any unfinished stream owned by `*this` before taking ownership from `other`.
  RequestDataSender& operator=(RequestDataSender&& other) noexcept;

  // Resets the underlying stream if the caller has not called `sendFinalData()` or
  // `sendTrailers()`.
  ~RequestDataSender();

  /**
   * Sends a non-final body chunk (`end_stream = false`).
   *
   * Suspends for backpressure if the upstream write buffer exceeds its high watermark. Callers
   * must not invoke this concurrently from multiple coroutines on the same sender.
   *
   * @param data body chunk to send. If `nullptr`, this call is a no-op and returns
   *             `absl::OkStatus()`.
   * @return `absl::OkStatus()` on success, `absl::FailedPreconditionError` if the stream has
   *         already closed, `absl::AbortedError` on stream reset, or `absl::CancelledError` if
   *         the coroutine is cancelled.
   */
  Coroutine::Task<absl::Status> sendData(Buffer::InstancePtr data);

  /**
   * Sends the final body chunk with `end_stream = true` and consumes this sender.
   *
   * Suspends for backpressure if the upstream write buffer exceeds its high watermark. Destroying
   * the returned task before awaiting it resets the underlying stream.
   *
   * @param data final body chunk to send, or `nullptr` to end the stream without additional data.
   * @return `absl::OkStatus()` on success, `absl::FailedPreconditionError` if the stream has
   *         already closed, `absl::AbortedError` on stream reset, or `absl::CancelledError` if
   *         the coroutine is cancelled.
   */
  Coroutine::Task<absl::Status> sendFinalData(Buffer::InstancePtr data) && {
    // Move the sender into the coroutine frame so dropping an unawaited task still resets the
    // stream.
    return sendFinalDataImpl(std::move(*this), std::move(data));
  }

  /**
   * Sends request trailers, ends the request stream, and consumes this sender.
   *
   * @param trailers request trailers to send. If `nullptr`, ends the stream without trailers.
   * @return `absl::OkStatus()` on success, `absl::FailedPreconditionError` if the stream has
   *         already closed, or `absl::AbortedError` if the stream was reset.
   */
  absl::Status sendTrailers(RequestTrailerMapPtr trailers) &&;

private:
  friend class RequestHeadersSender;
  friend class StreamState;

  explicit RequestDataSender(StreamStatePtr state);
  static Coroutine::Task<absl::Status> sendFinalDataImpl(RequestDataSender, Buffer::InstancePtr);

  StreamStatePtr state_;
};

/**
 * Move-only RAII handle for sending request headers on a full-duplex HTTP stream.
 *
 * Callers must call `sendHeaders()` or `sendFinalHeaders()`. Destroying an unconsumed sender
 * resets the underlying stream.
 */
class RequestHeadersSender {
public:
  RequestHeadersSender(const RequestHeadersSender&) = delete;
  RequestHeadersSender& operator=(const RequestHeadersSender&) = delete;
  RequestHeadersSender(RequestHeadersSender&&) noexcept = default;
  // Resets any unfinished stream owned by `*this` before taking ownership from `other`.
  RequestHeadersSender& operator=(RequestHeadersSender&& other) noexcept;

  // Resets the underlying stream if the caller has not called `sendHeaders()` or
  // `sendFinalHeaders()`.
  ~RequestHeadersSender();

  /**
   * Sends request headers (`end_stream = false`) and consumes this sender.
   *
   * @param headers request headers to send. If `nullptr`, resets the stream and returns an error.
   * @return a `RequestDataSender` on success, `absl::InvalidArgumentError` if `headers` is
   *         `nullptr`, `absl::FailedPreconditionError` if the stream has already closed, or
   *         `absl::AbortedError` if the stream was reset.
   */
  absl::StatusOr<RequestDataSender> sendHeaders(RequestHeaderMapPtr headers) &&;

  /**
   * Sends request headers with `end_stream = true` (no body or trailers) and consumes this sender.
   *
   * @param headers request headers to send. If `nullptr`, resets the stream and returns an error.
   * @return `absl::OkStatus()` on success, `absl::InvalidArgumentError` if `headers` is
   *         `nullptr`, `absl::FailedPreconditionError` if the stream has already closed, or
   *         `absl::AbortedError` if the stream was reset.
   */
  absl::Status sendFinalHeaders(RequestHeaderMapPtr headers) &&;

private:
  friend class StreamState;

  explicit RequestHeadersSender(StreamStatePtr state);

  StreamStatePtr state_;
};

/**
 * Handle for reading a stream's `StreamInfo::StreamInfo` during and after the stream's lifetime.
 *
 * While the underlying `AsyncClient::Stream` is alive, `streamInfo()` returns the live object.
 * When the underlying stream is destroyed, the stream info is copied into shared state (with
 * request headers set to `nullptr`) so `streamInfo()` stays valid afterward.
 *
 * Unlike sender and reader handles, destroying a `StreamInfoHandle` never resets the stream.
 * Callers must not hold the returned reference across a `co_await`, because the underlying stream
 * may be deferred-deleted and replaced by the copied snapshot while suspended.
 */
class StreamInfoHandle {
public:
  StreamInfoHandle(const StreamInfoHandle&) = default;
  StreamInfoHandle& operator=(const StreamInfoHandle&) = default;
  StreamInfoHandle(StreamInfoHandle&&) noexcept = default;
  StreamInfoHandle& operator=(StreamInfoHandle&&) noexcept = default;
  ~StreamInfoHandle() = default;

  /**
   * Returns the stream's `StreamInfo`.
   *
   * Note: `getRequestHeaders()` returns `nullptr` after the underlying stream is destroyed. Do not
   * hold the returned reference across a `co_await`.
   */
  const StreamInfo::StreamInfo& streamInfo() const;

private:
  friend class StreamState;

  explicit StreamInfoHandle(StreamStatePtr state);

  StreamStatePtr state_;
};

/**
 * Sends a complete HTTP request and awaits the buffered response.
 *
 * Implemented as a convenience wrapper around `start()` and `getFullResponse()`. Because
 * `Coroutine::Task` starts lazily, this function does not send the request until the caller awaits
 * the returned task. The caller must keep `async_client` alive until the returned task begins
 * executing.
 *
 * Because this wraps `AsyncClient::start()`, options handled only by `AsyncClient::send()` (such as
 * `parent_span_`, `child_span_name_`, `sampled_`, `discard_response_body`, and `context_`) are
 * ignored, and retrying requests with a body requires setting `options.buffer_body_for_retry`.
 * Callers that need `StreamInfo` (including on errors) should use `start()` with
 * `Stream::stream_info` and `ResponseHeadersReader::getFullResponse()`.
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
Coroutine::Task<absl::StatusOr<ResponseMessagePtr>>
request(Http::AsyncClient& async_client, RequestMessagePtr request,
        AsyncClient::StreamOptions options,
        uint64_t max_response_body_size = kDefaultMaxResponseBodySize);

/**
 * Split write, read, and inspection handles for a full-duplex HTTP stream.
 *
 * `sender`, `reader`, and `stream_info` share the underlying stream state and may be used from
 * separate coroutines on the same dispatcher thread. `stream_info` remains usable after `sender`
 * and `reader` have been consumed or after the stream ends.
 */
struct Stream {
  RequestHeadersSender sender;
  ResponseHeadersReader reader;
  StreamInfoHandle stream_info;
};

/**
 * Starts a full-duplex HTTP stream immediately without sending headers.
 *
 * Use `Stream::sender` to send request headers, body chunks, and trailers, `Stream::reader` to
 * stream response headers, body chunks, and trailers (or buffer the full response via
 * `ResponseHeadersReader::getFullResponse()`), and `Stream::stream_info` to inspect `StreamInfo`
 * during or after the stream. Streaming reads via `getData()` do not enforce a response buffer
 * limit.
 *
 * @param async_client client used to start the stream.
 * @param options stream configuration such as timeout, retry policy, and buffer limit.
 * @return a `Stream` containing the sender, reader, and stream info handles, or an error status if
 *         the stream could not be started.
 */
absl::StatusOr<Stream> start(Http::AsyncClient& async_client,
                             const AsyncClient::StreamOptions& options);

} // namespace Coro
} // namespace Http
} // namespace Envoy
