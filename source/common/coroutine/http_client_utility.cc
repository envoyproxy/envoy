#include "source/common/coroutine/http_client_utility.h"

#include <memory>
#include <utility>

#include "envoy/buffer/buffer.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/coroutine/status_macros.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/message_impl.h"

#include "absl/status/status.h"

namespace Envoy {
namespace Coroutine {
namespace Http {

namespace {

struct StreamHalves {
  RequestHeadersSender sender;
  ResponseHeadersReader reader;
};

// Starts a stream and drops its `StreamInfoHandle`. With no handle alive, the stream skips the
// `StreamInfo` copy when it is destroyed.
absl::StatusOr<StreamHalves>
startWithoutStreamInfo(Envoy::Http::AsyncClient& async_client,
                       const Envoy::Http::AsyncClient::StreamOptions& options) {
  auto stream = start(async_client, options);
  if (!stream.ok()) {
    return stream.status();
  }
  return StreamHalves{std::move(stream->sender), std::move(stream->reader)};
}

} // namespace

Task<absl::StatusOr<Envoy::Http::ResponseMessagePtr>> getFullResponse(ResponseHeadersReader reader,
                                                                      uint64_t max_body_size) {
  ASSIGN_OR_CO_RETURN(auto result, co_await std::move(reader).getHeaders());
  auto response = std::make_unique<Envoy::Http::ResponseMessageImpl>(std::move(result.headers));

  while (true) {
    ASSIGN_OR_CO_RETURN(auto chunk, co_await result.reader.getData());
    if (chunk == nullptr) {
      break;
    }
    // The buffered body never exceeds `max_body_size`, so the subtraction cannot wrap.
    if (chunk->length() > max_body_size - response->body().length()) {
      // Destroying `result.reader` on return resets the stream if it is still active.
      co_return absl::ResourceExhaustedError("response body exceeded maximum size");
    }
    response->body().move(*chunk);
  }

  ASSIGN_OR_CO_RETURN(auto trailers, co_await std::move(result.reader).getTrailers());
  if (trailers != nullptr) {
    response->trailers(std::move(trailers));
  }
  co_return response;
}

Task<absl::StatusOr<Envoy::Http::ResponseMessagePtr>>
request(Envoy::Http::AsyncClient& async_client, Envoy::Http::RequestMessagePtr request,
        Envoy::Http::AsyncClient::StreamOptions options, uint64_t max_response_body_size) {
  if (request == nullptr) {
    co_return absl::InvalidArgumentError("request must not be null");
  }
  CO_RETURN_IF_ERROR(co_await checkCancelled());
  ASSIGN_OR_CO_RETURN(auto stream, startWithoutStreamInfo(async_client, options));

  auto headers =
      Envoy::Http::createHeaderMap<Envoy::Http::RequestHeaderMapImpl>(request->headers());
  Envoy::Http::RequestTrailerMapPtr trailers;
  if (request->trailers() != nullptr) {
    trailers =
        Envoy::Http::createHeaderMap<Envoy::Http::RequestTrailerMapImpl>(*request->trailers());
  }
  Buffer::InstancePtr body;
  if (request->body().length() > 0) {
    body = std::make_unique<Buffer::OwnedImpl>();
    body->move(request->body());
  }

  if (body == nullptr && trailers == nullptr) {
    CO_RETURN_IF_ERROR(std::move(stream.sender).sendFinalHeaders(std::move(headers)));
  } else {
    ASSIGN_OR_CO_RETURN(auto sender, std::move(stream.sender).sendHeaders(std::move(headers)));
    absl::Status status;
    if (trailers == nullptr) {
      status = co_await std::move(sender).sendFinalData(std::move(body));
    } else {
      if (body != nullptr) {
        status = co_await sender.sendData(std::move(body));
      }
      if (status.ok()) {
        status = std::move(sender).sendTrailers(std::move(trailers));
      }
    }
    // A closed stream means the response already completed, for example with a local reply sent
    // from within `sendHeaders()`. Continue and read that response.
    if (!status.ok() && !absl::IsFailedPrecondition(status)) {
      co_return status;
    }
  }

  co_return co_await getFullResponse(std::move(stream.reader), max_response_body_size);
}

} // namespace Http
} // namespace Coroutine
} // namespace Envoy
