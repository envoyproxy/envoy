#pragma once

#include "envoy/event/dispatcher.h"
#include "envoy/http/conn_pool.h"
#include "envoy/network/connection.h"
#include "envoy/stats/timespan.h"

#include "source/common/common/linked_object.h"
#include "source/common/conn_pool/conn_pool_base.h"
#include "source/common/http/codec_client.h"
#include "source/common/http/http_server_properties_cache_impl.h"
#include "source/common/http/response_decoder_impl_base.h"
#include "source/common/http/utility.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Http {

struct HttpAttachContext : public Envoy::ConnectionPool::AttachContext {
  HttpAttachContext(Http::ResponseDecoder* d, Http::ConnectionPool::Callbacks* c)
      : decoder_(d), callbacks_(c) {
    if (ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.use_response_decoder_handle")) {
      decoder_handle_ = d->createResponseDecoderHandle();
    }
  }

  Http::ResponseDecoder* decoder_;
  Http::ConnectionPool::Callbacks* callbacks_;
  ResponseDecoderHandlePtr decoder_handle_;
};

// An implementation of Envoy::ConnectionPool::PendingStream for HTTP/1.1 and HTTP/2
class HttpPendingStream : public Envoy::ConnectionPool::PendingStream {
public:
  // OnPoolSuccess for HTTP requires both the decoder and callbacks. OnPoolFailure
  // requires only the callbacks, but passes both for consistency.
  HttpPendingStream(Envoy::ConnectionPool::ConnPoolImplBase& parent, Http::ResponseDecoder& decoder,
                    Http::ConnectionPool::Callbacks& callbacks, bool can_send_early_data)
      : Envoy::ConnectionPool::PendingStream(parent, can_send_early_data),
        context_(&decoder, &callbacks) {}

  Envoy::ConnectionPool::AttachContext& context() override { return context_; }
  HttpAttachContext context_;
};

class ActiveClient;

/* An implementation of Envoy::ConnectionPool::ConnPoolImplBase for shared code
 * between HTTP/1.1 and HTTP/2
 *
 * NOTE: The connection pool does NOT do DNS resolution. It assumes it is being given a numeric IP
 *       address. Higher layer code should handle resolving DNS on error and creating a new pool
 *       bound to a different IP address.
 */
class HttpConnPoolImplBase : public Envoy::ConnectionPool::ConnPoolImplBase,
                             public Http::ConnectionPool::Instance {
public:
  HttpConnPoolImplBase(
      Upstream::HostConstSharedPtr host, Upstream::ResourcePriority priority,
      Event::Dispatcher& dispatcher, const Network::ConnectionSocket::OptionsSharedPtr& options,
      const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
      Random::RandomGenerator& random_generator, Upstream::ClusterConnectivityState& state,
      std::vector<Http::Protocol> protocols, Server::OverloadManager& overload_manager);
  ~HttpConnPoolImplBase() override;

  // Event::DeferredDeletable
  void deleteIsPending() override { deleteIsPendingImpl(); }

  // ConnectionPool::Instance
  void addIdleCallback(IdleCb cb) override { addIdleCallbackImpl(cb); }
  bool isIdle() const override { return isIdleImpl(); }
  void drainConnections(Envoy::ConnectionPool::DrainBehavior drain_behavior) override {
    drainConnectionsImpl(drain_behavior);
  }
  Upstream::HostDescriptionConstSharedPtr host() const override { return host_; }
  const Network::ConnectionSocket::OptionsSharedPtr& socketOptions() override {
    return Envoy::ConnectionPool::ConnPoolImplBase::socketOptions();
  }
  ConnectionPool::Cancellable* newStream(Http::ResponseDecoder& response_decoder,
                                         Http::ConnectionPool::Callbacks& callbacks,
                                         const Instance::StreamOptions& options) override;
  bool maybePreconnect(float ratio) override { return maybePreconnectImpl(ratio); }
  bool hasActiveConnections() const override;
  ConnectionPool::OpenIdleConnectionResult openIdleConnection() override {
    return http2_only_ ? openIdleConnectionImpl()
                       : ConnectionPool::OpenIdleConnectionResult::NotSupported;
  }

  // Creates a new PendingStream and enqueues it into the queue.
  ConnectionPool::Cancellable* newPendingStream(Envoy::ConnectionPool::AttachContext& context,
                                                bool can_send_early_data) override;
  void onPoolFailure(const Upstream::HostDescriptionConstSharedPtr& host_description,
                     absl::string_view failure_reason, ConnectionPool::PoolFailureReason reason,
                     Envoy::ConnectionPool::AttachContext& context) override {
    auto* callbacks = typedContext<HttpAttachContext>(context).callbacks_;
    callbacks->onPoolFailure(reason, failure_reason, host_description);
  }
  void onPoolReady(Envoy::ConnectionPool::ActiveClient& client,
                   Envoy::ConnectionPool::AttachContext& context) override;

  virtual CodecClientPtr createCodecClient(Upstream::Host::CreateConnectionData& data) PURE;
  Random::RandomGenerator& randomGenerator() { return random_generator_; }

  virtual std::optional<HttpServerPropertiesCache::Origin>& origin() { return origin_; }
  virtual Http::HttpServerPropertiesCacheSharedPtr cache() { return nullptr; }

protected:
  friend class ActiveClient;

  void setOrigin(std::optional<HttpServerPropertiesCache::Origin> origin) { origin_ = origin; }

  Random::RandomGenerator& random_generator_;

private:
  std::optional<HttpServerPropertiesCache::Origin> origin_;
  // True if the pool serves HTTP/2 alone. A pool that negotiates its protocol by ALPN is false,
  // since its caller cannot know an idle connection it asked for will be HTTP/2.
  const bool http2_only_;
};

// An implementation of Envoy::ConnectionPool::ActiveClient for HTTP/1.1 and HTTP/2
class ActiveClient : public Envoy::ConnectionPool::ActiveClient {
public:
  ActiveClient(HttpConnPoolImplBase& parent, uint32_t lifetime_stream_limit,
               uint32_t effective_concurrent_stream_limit,
               uint32_t configured_concurrent_stream_limit,
               OptRef<Upstream::Host::CreateConnectionData> opt_data,
               Envoy::ConnectionPool::ActiveClient* handoff_client = nullptr)
      : Envoy::ConnectionPool::ActiveClient(parent, lifetime_stream_limit,
                                            effective_concurrent_stream_limit,
                                            configured_concurrent_stream_limit, handoff_client) {
    if (opt_data.has_value()) {
      initialize(opt_data.value(), parent);
      return;
    }
    // The static cast makes sure we call the base class host() and not
    // HttpConnPoolImplBase::host which is of a different type.
    Upstream::Host::CreateConnectionData data =
        static_cast<Envoy::ConnectionPool::ConnPoolImplBase*>(&parent)->host()->createConnection(
            parent.dispatcher(), parent.socketOptions(), parent.transportSocketOptions());
    initialize(data, parent);
  }

  void initialize(Upstream::Host::CreateConnectionData& data, HttpConnPoolImplBase& parent) {
    real_host_description_ = data.host_description_;
    codec_client_ = parent.createCodecClient(data);
    codec_client_->addConnectionCallbacks(*this);
    Upstream::ClusterTrafficStats& traffic_stats = *parent_.host()->cluster().trafficStats();
    codec_client_->setConnectionStats(
        {traffic_stats.upstream_cx_rx_bytes_total_, traffic_stats.upstream_cx_rx_bytes_buffered_,
         traffic_stats.upstream_cx_tx_bytes_total_, traffic_stats.upstream_cx_tx_bytes_buffered_,
         &traffic_stats.bind_errors_, nullptr});
  }

  void initializeReadFilters() override { codec_client_->initializeReadFilters(); }
  std::optional<Http::Protocol> protocol() const override { return codec_client_->protocol(); }
  void close(Network::ConnectionCloseType type, absl::string_view details) override {
    codec_client_->close(type, details);
  }
  virtual Http::RequestEncoder& newStreamEncoder(Http::ResponseDecoder& response_decoder) PURE;
  virtual Http::RequestEncoder&
  newStreamEncoder(Http::ResponseDecoderHandlePtr response_decoder_handle) PURE;
  void onEvent(Network::ConnectionEvent event) override {
    // Record request metrics only for successfully connected connections that handled requests
    if ((event == Network::ConnectionEvent::LocalClose ||
         event == Network::ConnectionEvent::RemoteClose) &&
        hasHandshakeCompleted()) {
      parent_.host()->cluster().trafficStats()->upstream_rq_per_cx_.recordValue(request_count_);
    }
    parent_.onConnectionEvent(*this, codec_client_->connectionFailureReason(), event);
  }
  uint32_t numActiveStreams() const override { return codec_client_->numActiveRequests(); }
  uint64_t id() const override { return codec_client_->id(); }
  HttpConnPoolImplBase& parent() { return *static_cast<HttpConnPoolImplBase*>(&parent_); }

  Http::CodecClientPtr codec_client_;
  // Request tracking for HTTP protocols
  uint32_t request_count_{0};
};

/* An implementation of Envoy::ConnectionPool::ConnPoolImplBase for HTTP/1 and HTTP/2
 */
class FixedHttpConnPoolImpl : public HttpConnPoolImplBase {
public:
  using CreateClientFn =
      std::function<Envoy::ConnectionPool::ActiveClientPtr(HttpConnPoolImplBase* pool)>;
  using CreateCodecFn = std::function<CodecClientPtr(Upstream::Host::CreateConnectionData& data,
                                                     HttpConnPoolImplBase* pool)>;

  FixedHttpConnPoolImpl(
      Upstream::HostConstSharedPtr host, Upstream::ResourcePriority priority,
      Event::Dispatcher& dispatcher, const Network::ConnectionSocket::OptionsSharedPtr& options,
      const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
      Random::RandomGenerator& random_generator, Upstream::ClusterConnectivityState& state,
      CreateClientFn client_fn, CreateCodecFn codec_fn, std::vector<Http::Protocol> protocols,
      Server::OverloadManager& overload_manager,
      std::optional<Http::HttpServerPropertiesCache::Origin> origin = std::nullopt,
      Http::HttpServerPropertiesCacheSharedPtr cache = nullptr)
      : HttpConnPoolImplBase(host, priority, dispatcher, options, transport_socket_options,
                             random_generator, state, protocols, overload_manager),
        codec_fn_(codec_fn), client_fn_(client_fn), protocol_(protocols[0]), cache_(cache) {
    setOrigin(origin);
    ASSERT(protocols.size() == 1);
  }

  CodecClientPtr createCodecClient(Upstream::Host::CreateConnectionData& data) override {
    return codec_fn_(data, this);
  }

  Envoy::ConnectionPool::ActiveClientPtr instantiateActiveClient() override {
    return client_fn_(this);
  }

  absl::string_view protocolDescription() const override {
    return Utility::getProtocolString(protocol_);
  }

  Http::HttpServerPropertiesCacheSharedPtr cache() override { return cache_; }

protected:
  const CreateCodecFn codec_fn_;
  const CreateClientFn client_fn_;
  const Http::Protocol protocol_;

  Http::HttpServerPropertiesCacheSharedPtr cache_;
};

/**
 * Active client base for HTTP/2 and HTTP/3
 */
class MultiplexedActiveClientBase : public CodecClientCallbacks,
                                    public Http::ConnectionCallbacks,
                                    public Envoy::Http::ActiveClient {
public:
  MultiplexedActiveClientBase(HttpConnPoolImplBase& parent, uint32_t effective_concurrent_streams,
                              uint32_t max_configured_concurrent_streams, Stats::Counter& cx_total,
                              OptRef<Upstream::Host::CreateConnectionData> data,
                              Envoy::ConnectionPool::ActiveClient* handoff_client = nullptr);
  ~MultiplexedActiveClientBase() override = default;
  // Caps max streams per connection below 2^31 to prevent overflow.
  static uint32_t maxStreamsPerConnection(uint32_t max_streams_config);

  // ConnPoolImpl::ActiveClient
  bool closingWithIncompleteStream() const override;
  RequestEncoder& newStreamEncoder(ResponseDecoder& response_decoder) override;
  RequestEncoder& newStreamEncoder(ResponseDecoderHandlePtr response_decoder_handle) override;

  // CodecClientCallbacks
  void onStreamDestroy() override;
  void onStreamReset(Http::StreamResetReason reason) override;

  // Http::ConnectionCallbacks
  void onGoAway(Http::GoAwayErrorCode error_code) override;
  void onSettings(ReceivedSettings& settings) override;

private:
  bool closed_with_active_rq_{};
};

} // namespace Http

} // namespace Envoy
