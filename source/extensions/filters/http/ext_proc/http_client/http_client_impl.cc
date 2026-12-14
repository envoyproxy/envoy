#include "source/extensions/filters/http/ext_proc/http_client/http_client_impl.h"

#include "source/common/common/enum_to_int.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/message_impl.h"
#include "source/common/http/utility.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExternalProcessing {

using StreamBase = Envoy::Extensions::Common::ExternalProcessing::StreamBase;
using RequestCallbacks = Envoy::Extensions::Common::ExternalProcessing::RequestCallbacks<
    envoy::service::ext_proc::v3::ProcessingResponse>;

namespace {
Http::RequestHeaderMapPtr buildHttpRequestHeaders(absl::string_view uri, const uint64_t stream_id) {
  absl::string_view host, path;
  Envoy::Http::Utility::extractHostPathFromUri(uri, host, path);
  ENVOY_LOG_MISC(debug, " Ext_Proc HTTP client send request to uri {}, host {}, path {}", uri, host,
                 path);

  // Construct a HTTP POST message.
  const Envoy::Http::HeaderValues& header_values = Envoy::Http::Headers::get();
  Http::RequestHeaderMapPtr headers =
      Envoy::Http::createHeaderMap<Envoy::Http::RequestHeaderMapImpl>(
          {{header_values.Method, "POST"},
           {header_values.Scheme, "http"},
           {header_values.Path, std::string(path)},
           {header_values.ContentType, "application/json"},
           {header_values.RequestId, std::to_string(stream_id)},
           {header_values.Host, std::string(host)}});
  return headers;
}

} // namespace

void ExtProcHttpClient::sendRequest(envoy::service::ext_proc::v3::ProcessingRequest&& req, bool,
                                    const uint64_t stream_id, RequestCallbacks* callbacks,
                                    StreamBase*) {
  // Cancel any active requests.
  cancel();
  callbacks_ = callbacks;

  // Transcode req message into JSON string.
  auto req_in_json = MessageUtil::getJsonStringFromMessage(req);
  if (req_in_json.ok()) {
    const envoy::config::core::v3::HttpUri& http_uri =
        config_.http_service().http_service().http_uri();
    Http::RequestHeaderMapPtr headers = buildHttpRequestHeaders(http_uri.uri(), stream_id);
    headers_applicator_->apply(*headers);

    auto options = Http::AsyncClient::RequestOptions()
                       .setTimeout(std::chrono::milliseconds(
                           DurationUtil::durationToMilliseconds(http_uri.timeout())))
                       .setSendInternal(false)
                       .setSendXff(false);
    const std::string& cluster = http_uri.cluster();
    const auto thread_local_cluster = context().clusterManager().getThreadLocalCluster(cluster);
    if (thread_local_cluster) {
      active_request_ =
          thread_local_cluster->httpAsyncClient().startRequest(std::move(headers), *this, options);
      if (active_request_ != nullptr) {
        Buffer::OwnedImpl body(req_in_json.value());
        active_request_->sendData(body, true);
      }
    } else {
      ENVOY_LOG(error, "ext_proc cluster {} does not exist in the config", cluster);
    }
  }
}

void ExtProcHttpClient::onSuccess(const Http::AsyncClient::Request&,
                                  Http::ResponseMessagePtr&& response) {
  auto status = Envoy::Http::Utility::getResponseStatusOrNullopt(response->headers());
  if (status.has_value()) {
    uint64_t status_code = status.value();
    if (status_code == Envoy::enumToInt(Envoy::Http::Code::OK)) {
      const size_t body_len = response->body().length();
      envoy::service::ext_proc::v3::ProcessingResponse response_msg;
      if (body_len > 0) {
        const absl::string_view msg_body(
            static_cast<const char*>(response->body().linearize(body_len)), body_len);
        bool has_unknown_field;
        const absl::Status& status =
            MessageUtil::loadFromJsonNoThrow(msg_body, response_msg, has_unknown_field);
        if (!status.ok()) {
          ENVOY_LOG(
              error,
              "The HTTP response body can not be decoded into a ProcessResponse proto message");
          onError();
          return;
        }
      } else {
        ENVOY_LOG(error, "Response body is empty");
        onError();
        return;
      }
      if (callbacks_) {
        // The callback may send the next request on this client before it returns, for example
        // when the filter encodes a local reply on the same call stack. Clear callbacks_ before
        // the call, and afterwards forget the completed request only if no new request replaced
        // it. active_request_ stays set during the call so that getStreamInfo() still returns the
        // completed request's stream info.
        RequestCallbacks* callbacks = std::exchange(callbacks_, nullptr);
        const Http::AsyncClient::OngoingRequest* completed_request = active_request_;
        callbacks->onComplete(response_msg);
        if (active_request_ == completed_request) {
          active_request_ = nullptr;
        }
      }
    } else {
      ENVOY_LOG(error, "Response status is not OK, status: {}", status_code);
      onError();
    }
  } else {
    // This occurs if the response headers are invalid.
    ENVOY_LOG(error, "Failed to get the response because response headers are not valid.");
    onError();
  }
}

void ExtProcHttpClient::onFailure(const Http::AsyncClient::Request&,
                                  Http::AsyncClient::FailureReason reason) {
  ASSERT(reason == Http::AsyncClient::FailureReason::Reset ||
         reason == Http::AsyncClient::FailureReason::ExceedResponseBufferLimit);
  ENVOY_LOG(error, "Request failed: stream has been reset");
  onError();
}

const Envoy::StreamInfo::StreamInfo* ExtProcHttpClient::getStreamInfo() const {
  if (active_request_ != nullptr) {
    return &active_request_->streamInfo();
  } else {
    return nullptr;
  }
}

void ExtProcHttpClient::onError() {
  ENVOY_LOG(error, "ext_proc HTTP client error condition happens.");
  // As in onSuccess(), the callback may send the next request on this client.
  const Http::AsyncClient::OngoingRequest* failed_request = active_request_;
  if (RequestCallbacks* callbacks = std::exchange(callbacks_, nullptr); callbacks != nullptr) {
    callbacks->onError();
  }
  if (active_request_ == failed_request) {
    active_request_ = nullptr;
  }
}

void ExtProcHttpClient::cancel() {
  callbacks_ = nullptr;
  if (active_request_) {
    active_request_->cancel();
    active_request_ = nullptr;
  }
}

} // namespace ExternalProcessing
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
