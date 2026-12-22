#pragma once

#include <atomic>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "envoy/access_log/access_log.h"
#include "envoy/http/filter.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/buffer/watermark_buffer.h"
#include "source/common/common/linked_object.h"
#include "source/common/common/thread.h"
#include "source/common/grpc/context_impl.h"
#include "source/common/http/utility.h"
#include "source/common/secret/secret_provider_impl.h"
#include "source/extensions/filters/common/expr/evaluator.h"

#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"
#include "contrib/envoy/extensions/filters/http/golang/v3alpha/golang.pb.h"
#include "contrib/golang/common/dso/dso.h"
#include "contrib/golang/filters/http/source/processor_state.h"
#include "contrib/golang/filters/http/source/stats.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Golang {

enum class MetricType {
  Counter = 0,
  Gauge = 1,
  Histogram = 2,
  Max = 2,
};

class MetricStore {
public:
  MetricStore(Stats::ScopeSharedPtr scope) : scope_(scope) {}

  static constexpr uint32_t kMetricTypeMask = 0x3;
  static constexpr uint32_t kMetricIdIncrement = 0x4;

  uint32_t nextCounterMetricId() { return next_counter_metric_id_ += kMetricIdIncrement; }
  uint32_t nextGaugeMetricId() { return next_gauge_metric_id_ += kMetricIdIncrement; }
  uint32_t nextHistogramMetricId() { return next_histogram_metric_id_ += kMetricIdIncrement; }

  absl::flat_hash_map<uint32_t, Stats::Counter*> counters_;
  absl::flat_hash_map<uint32_t, Stats::Gauge*> gauges_;
  absl::flat_hash_map<uint32_t, Stats::Histogram*> histograms_;

  Stats::ScopeSharedPtr scope_;

private:
  uint32_t next_counter_metric_id_ = static_cast<uint32_t>(MetricType::Counter);
  uint32_t next_gauge_metric_id_ = static_cast<uint32_t>(MetricType::Gauge);
  uint32_t next_histogram_metric_id_ = static_cast<uint32_t>(MetricType::Histogram);
};

using MetricStoreSharedPtr = std::shared_ptr<MetricStore>;

// NOLINTNEXTLINE(readability-identifier-naming)
struct httpConfigInternal;

class SecretReader {
public:
  SecretReader(const envoy::extensions::filters::http::golang::v3alpha::Config& proto_config,
               Server::Configuration::GenericFactoryContext& context);
  std::optional<const std::string> secret(const std::string& name) const;

private:
  absl::flat_hash_map<std::string, Secret::ThreadLocalGenericSecretProviderPtr> secrets_;
};
/**
 * The memory limits that live filter configs set on each Go library, so that a limit lasts as long
 * as the config that set it. The newest config's limit applies. When a config is destroyed, as it
 * is when Envoy rejects the update that created it, the limit of the next newest config applies, or
 * the library's original limit once none is left.
 */
class MemoryLimitRegistry : Logger::Loggable<Logger::Id::golang> {
public:
  // Takes its config's limit out of the registry when destroyed.
  class Handle {
  public:
    Handle(MemoryLimitRegistry& registry, const void* runtime, std::string library_id, uint64_t id)
        : registry_(registry), runtime_(runtime), library_id_(std::move(library_id)), id_(id) {}
    ~Handle() { registry_.remove(runtime_, library_id_, id_); }

  private:
    MemoryLimitRegistry& registry_;
    const void* const runtime_;
    const std::string library_id_;
    const uint64_t id_;
  };
  using HandlePtr = std::unique_ptr<Handle>;

  static MemoryLimitRegistry& get();

  // Sets the memory limit of the library's Go runtime to limit bytes, 0 meaning no limit, until the
  // returned handle is destroyed. library_id is used in logs.
  HandlePtr add(const std::string& library_id, Dso::HttpFilterDsoPtr dso, uint64_t limit);

private:
  struct Library {
    Dso::HttpFilterDsoPtr dso;
    // The limit that the Go runtime had before Envoy set one.
    GoInt64 original{0};
    // The id and limit of each live config, oldest first.
    std::list<std::pair<uint64_t, GoInt64>> limits;
  };

  void remove(const void* runtime, const std::string& library_id, uint64_t id);
  // Returns the previous limit.
  GoInt64 setLimit(const std::string& library_id, Library& library, GoInt64 limit)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  absl::Mutex mutex_;
  // Keyed by dlopen handle: library ids that load the same file share one Go runtime.
  absl::flat_hash_map<const void*, Library> libraries_ ABSL_GUARDED_BY(mutex_);
  uint64_t next_id_ ABSL_GUARDED_BY(mutex_){1};
};

/**
 * Configuration for the HTTP golang extension filter.
 */
class FilterConfig : public std::enable_shared_from_this<FilterConfig>,
                     Logger::Loggable<Logger::Id::golang> {
public:
  FilterConfig(const envoy::extensions::filters::http::golang::v3alpha::Config& proto_config,
               Dso::HttpFilterDsoPtr dso_lib, const std::string& stats_prefix,
               Server::Configuration::GenericFactoryContext& context);
  ~FilterConfig();

  const std::string& soId() const { return so_id_; }
  const std::string& soPath() const { return so_path_; }
  const std::string& pluginName() const { return plugin_name_; }
  uint64_t getConfigId();
  GolangFilterStats& stats() { return stats_; }
  const SecretReader& getSecretReader() const { return *secret_reader_; }
  bool continueOnPanic() const { return continue_on_panic_; }

  // Creates the plugin config in Go, then applies library_memory_limit_bytes if it is set.
  absl::Status newGoPluginConfig();
  CAPIStatus defineMetric(uint32_t metric_type, absl::string_view name, uint32_t* metric_id);
  CAPIStatus incrementMetric(uint32_t metric_id, int64_t offset);
  CAPIStatus getMetric(uint32_t metric_id, uint64_t* value);
  CAPIStatus recordMetric(uint32_t metric_id, uint64_t value);

private:
  void applyMemoryLimit();

  const std::string plugin_name_;
  const std::string so_id_;
  const std::string so_path_;
  const Protobuf::Any plugin_config_;
  uint32_t concurrency_;
  const bool continue_on_panic_;
  const std::optional<uint64_t> memory_limit_bytes_;
  MemoryLimitRegistry::HandlePtr memory_limit_;

  GolangFilterStats stats_;

  Dso::HttpFilterDsoPtr dso_lib_;
  uint64_t config_id_{0};
  // TODO(StarryVae): use rwlock.
  Thread::MutexBasicLockable mutex_{};
  MetricStoreSharedPtr metric_store_ ABSL_GUARDED_BY(mutex_);
  // filter level config is created in C++ side, and freed by Golang GC finalizer.
  httpConfigInternal* config_{nullptr};

  std::shared_ptr<SecretReader> secret_reader_;
};

using FilterConfigSharedPtr = std::shared_ptr<FilterConfig>;

class RoutePluginConfig : public std::enable_shared_from_this<RoutePluginConfig>,
                          Logger::Loggable<Logger::Id::golang> {
public:
  RoutePluginConfig(const std::string plugin_name,
                    const envoy::extensions::filters::http::golang::v3alpha::RouterPlugin& config);
  ~RoutePluginConfig();
  uint64_t getConfigId();
  uint64_t getMergedConfigId(uint64_t parent_id);

private:
  const std::string plugin_name_;
  const Protobuf::Any plugin_config_;

  Dso::HttpFilterDsoPtr dso_lib_;
  uint64_t config_id_{0};
  // since these two fields are updated in worker threads, we need to protect them with a mutex.
  uint64_t merged_config_id_ ABSL_GUARDED_BY(mutex_){0};
  uint64_t cached_parent_id_ ABSL_GUARDED_BY(mutex_){0};

  absl::Mutex mutex_;
  // route level config, no Golang GC finalizer.
  httpConfig config_;
};

using RoutePluginConfigPtr = std::shared_ptr<RoutePluginConfig>;

/**
 * Route configuration for the filter.
 */
class FilterConfigPerRoute : public Router::RouteSpecificFilterConfig,
                             Logger::Loggable<Logger::Id::golang> {
public:
  FilterConfigPerRoute(const envoy::extensions::filters::http::golang::v3alpha::ConfigsPerRoute&,
                       Server::Configuration::ServerFactoryContext&);
  uint64_t getPluginConfigId(uint64_t parent_id, const std::string& plugin_name) const;

  ~FilterConfigPerRoute() override { plugins_config_.clear(); }

private:
  std::map<std::string, RoutePluginConfigPtr> plugins_config_;
};

enum class DestroyReason {
  Normal,
  Terminate,
};

// Value returned by ciphersuiteId() when no ciphersuite is negotiated.
// See envoy/ssl/connection.h for reference.
constexpr uint16_t SSL_INVALID_CIPHERSUITE_ID = 0xffff;

enum class EnvoyValue {
  // Stream info values (1-99)
  RouteName = 1,
  FilterChainName,
  Protocol,
  ResponseCode,
  ResponseCodeDetails,
  AttemptCount,
  DownstreamLocalAddress,
  DownstreamRemoteAddress,
  UpstreamLocalAddress,
  UpstreamRemoteAddress,
  UpstreamClusterName,
  VirtualClusterName,

  // SSL values (100-199)
  SslConnectionExists = 100,
  SslPeerCertificatePresented,
  SslPeerCertificateValidated,
  SslCiphersuiteId,
  SslValidFromPeerCertificate,
  SslExpirationPeerCertificate,
  SslSha256PeerCertificateDigest,
  SslSerialNumberPeerCertificate,
  SslSubjectPeerCertificate,
  SslIssuerPeerCertificate,
  SslSubjectLocalCertificate,
  SslTlsVersion,
  SslCiphersuiteString,
  SslSessionId,
  SslUrlEncodedPemEncodedPeerCertificate,
  SslUrlEncodedPemEncodedPeerCertificateChain,
  SslUriSanPeerCertificate,
  SslUriSanLocalCertificate,
  SslDnsSansPeerCertificate,
  SslDnsSansLocalCertificate,
};

class Filter;

// Go code only touch the fields in httpRequest
class HttpRequestInternal : public httpRequest {
public:
  HttpRequestInternal(Filter& filter)
      : decoding_state_(filter, this), encoding_state_(filter, this) {
    configId = 0;
  }

  void setWeakFilter(std::weak_ptr<Filter> f) { filter_ = f; }
  const std::weak_ptr<Filter>& weakFilter() const { return filter_; }

  DecodingProcessorState& decodingState() { return decoding_state_; }
  EncodingProcessorState& encodingState() { return encoding_state_; }

  // anchor a string temporarily, make sure it won't be freed before copied to Go.
  std::string strValue;

private:
  std::weak_ptr<Filter> filter_;

  // The state of the filter on both the encoding and decoding side.
  DecodingProcessorState decoding_state_;
  EncodingProcessorState encoding_state_;
};

// Wrapper HttpRequestInternal to DeferredDeletable.
// Since we want keep httpRequest at the top of the HttpRequestInternal,
// so, HttpRequestInternal can not inherit the virtual class DeferredDeletable.
class HttpRequestInternalWrapper : public Envoy::Event::DeferredDeletable {
public:
  HttpRequestInternalWrapper(HttpRequestInternal* req) : req_(req) {}
  ~HttpRequestInternalWrapper() override { delete req_; }

private:
  HttpRequestInternal* req_;
};

/**
 * See docs/configuration/http_filters/golang_extension_filter.rst
 */
class Filter : public Http::StreamFilter,
               public std::enable_shared_from_this<Filter>,
               public Filters::Common::Expr::StreamActivation,
               Logger::Loggable<Logger::Id::golang>,
               public AccessLog::Instance {
public:
  explicit Filter(FilterConfigSharedPtr config, Dso::HttpFilterDsoPtr dynamic_lib,
                  uint32_t worker_id)
      : config_(config), dynamic_lib_(dynamic_lib), req_(new HttpRequestInternal(*this)),
        decoding_state_(req_->decodingState()), encoding_state_(req_->encodingState()) {
    // req is used by go, so need to use raw memory and then it is safe to release at the gc
    // finalize phase of the go object.
    req_->plugin_name.data = config_->pluginName().data();
    req_->plugin_name.len = config_->pluginName().length();
    req_->worker_id = worker_id;
    ENVOY_LOG(debug, "initilizing Golang Filter, decode state: {}, encode state: {}",
              decoding_state_.stateStr(), encoding_state_.stateStr());
  }

  // Http::StreamFilterBase
  void onStreamComplete() override;
  void onDestroy() ABSL_LOCKS_EXCLUDED(mutex_) override;
  Http::LocalErrorStatus onLocalReply(const LocalReplyData&) override;

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus decodeData(Buffer::Instance&, bool) override;
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override;
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    decoding_state_.setDecoderFilterCallbacks(callbacks);
    // We initializes dispatcher as soon as it is available.
    dispatcher_ = &callbacks.dispatcher();
    worker_thread_id_ = std::this_thread::get_id();
  }

  // Http::StreamEncoderFilter
  Http::Filter1xxHeadersStatus encode1xxHeaders(Http::ResponseHeaderMap&) override {
    return Http::Filter1xxHeadersStatus::Continue;
  }
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap& trailers) override;
  Http::FilterMetadataStatus encodeMetadata(Http::MetadataMap&) override {
    return Http::FilterMetadataStatus::Continue;
  }

  void setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks& callbacks) override {
    encoding_state_.setEncoderFilterCallbacks(callbacks);
  }

  // AccessLog::Instance
  void log(const Formatter::Context& log_context, const StreamInfo::StreamInfo& info) override;

  CAPIStatus clearRouteCache(bool refresh);
  void clearRouteCacheInternal(bool refresh);
  CAPIStatus continueStatus(ProcessorState& state, GolangStatus status);

  CAPIStatus sendLocalReply(ProcessorState& state, Http::Code response_code, std::string body_text,
                            std::function<void(Http::ResponseHeaderMap& headers)> modify_headers,
                            Grpc::Status::GrpcStatus grpc_status, std::string details);

  CAPIStatus sendPanicReply(ProcessorState& state, absl::string_view details);

  CAPIStatus addData(ProcessorState& state, absl::string_view data, bool is_streaming);
  CAPIStatus injectData(ProcessorState& state, absl::string_view data);

  CAPIStatus getHeader(ProcessorState& state, absl::string_view key, uint64_t* value_data,
                       int* value_len);
  CAPIStatus copyHeaders(ProcessorState& state, GoString* go_strs, char* go_buf);
  CAPIStatus setHeader(ProcessorState& state, absl::string_view key, absl::string_view value,
                       headerAction act);
  CAPIStatus removeHeader(ProcessorState& state, absl::string_view key);
  CAPIStatus copyBuffer(ProcessorState& state, Buffer::Instance* buffer, char* data);
  CAPIStatus drainBuffer(ProcessorState& state, Buffer::Instance* buffer, uint64_t length);
  CAPIStatus setBufferHelper(ProcessorState& state, Buffer::Instance* buffer,
                             absl::string_view& value, bufferAction action);
  CAPIStatus copyTrailers(ProcessorState& state, GoString* go_strs, char* go_buf);
  CAPIStatus setTrailer(ProcessorState& state, absl::string_view key, absl::string_view value,
                        headerAction act);
  CAPIStatus removeTrailer(ProcessorState& state, absl::string_view key);
  CAPIStatus setUpstreamOverrideHost(ProcessorState& state, absl::string_view host, bool strict);

  CAPIStatus getStringValue(int id, uint64_t* value_data, int* value_len);
  CAPIStatus getIntegerValue(int id, uint64_t* value);

  CAPIStatus getDynamicMetadata(const std::string& filter_name, uint64_t* buf_data, int* buf_len);
  CAPIStatus setDynamicMetadata(std::string filter_name, std::string key, absl::string_view buf);
  CAPIStatus setStringFilterState(absl::string_view key, absl::string_view value, int state_type,
                                  int life_span, int stream_sharing);
  CAPIStatus getStringFilterState(absl::string_view key, uint64_t* value_data, int* value_len);
  CAPIStatus getStringProperty(absl::string_view path, uint64_t* value_data, int* value_len,
                               GoInt32* rc);
  CAPIStatus getSecret(absl::string_view key, uint64_t* value_data, int* value_len);
  CAPIStatus setDrainConnectionUponCompletion();

  bool isProcessingInGo() {
    return decoding_state_.isProcessingInGo() || encoding_state_.isProcessingInGo();
  }
  void deferredDeleteRequest(HttpRequestInternal* req);

private:
  friend class TestFilter;

  // Lock-free destroy check. The flag is set once, with release ordering, by onDestroy() on the
  // worker thread; concurrent off-thread cgo callers do an acquire load to detect destruction
  // without taking mutex_. See header note on has_destroyed_ below.
  bool hasDestroyed() { return has_destroyed_.load(std::memory_order_acquire); };
  const StreamInfo::StreamInfo& streamInfo() const { return decoding_state_.streamInfo(); }
  StreamInfo::StreamInfo& streamInfo() { return decoding_state_.streamInfo(); }
  // Whether the caller is on the worker thread of this stream. This is called from Go threads, so
  // it must not dereference anything that the worker thread may be destroying at the same time:
  // neither the filter callbacks, which are owned by the stream, nor the dispatcher.
  bool isThreadSafe() const { return std::this_thread::get_id() == worker_thread_id_; };
  // Posts to the worker thread, usually from a Go thread. mutex_ is held across the destroy check
  // and the post, so that onDestroy() on the worker thread waits for it: the worker thread, and so
  // its dispatcher, cannot go away in between. Nothing is posted once the filter is destroyed.
  void postToWorker(Event::PostCb cb) ABSL_LOCKS_EXCLUDED(mutex_) {
    Thread::LockGuard lock(mutex_);
    if (!hasDestroyed()) {
      dispatcher_->post(std::move(cb));
    }
  }
  // Lock for CAPI methods guarded by mutex_, null on the worker thread. See mutex_ below.
  Thread::BasicLockable* offThreadMutex() { return isThreadSafe() ? nullptr : &mutex_; }
  Event::Dispatcher& getDispatcher() { return *dispatcher_; }

  bool doHeaders(ProcessorState& state, Http::RequestOrResponseHeaderMap& headers, bool end_stream);
  GolangStatus doHeadersGo(ProcessorState& state, Http::RequestOrResponseHeaderMap& headers,
                           bool end_stream);
  bool doData(ProcessorState& state, Buffer::Instance&, bool);
  bool doDataGo(ProcessorState& state, Buffer::Instance& data, bool end_stream);
  bool doTrailer(ProcessorState& state, Http::HeaderMap& trailers);
  bool doTrailerGo(ProcessorState& state, Http::HeaderMap& trailers);

  // return true when it is first inited.
  bool initRequest();

  uint64_t getMergedConfigId();

  void continueEncodeLocalReply(ProcessorState& state);
  void continueStatusInternal(ProcessorState& state, GolangStatus status);
  CAPIStatus continueAfterPanic(ProcessorState& state);
  void continueData(ProcessorState& state);

  void sendLocalReplyInternal(ProcessorState& state, Http::Code response_code,
                              absl::string_view body_text,
                              std::function<void(Http::ResponseHeaderMap& headers)> modify_headers,
                              Grpc::Status::GrpcStatus grpc_status, absl::string_view details);

  void setDynamicMetadataInternal(std::string filter_name, std::string key,
                                  const absl::string_view& buf);

  void populateSliceWithMetadata(const std::string& filter_name, uint64_t* buf_data, int* buf_len);

  CAPIStatus getStringPropertyCommon(absl::string_view path, uint64_t* value_data, int* value_len);
  CAPIStatus getStringPropertyInternal(absl::string_view path, std::string* result);
  std::optional<google::api::expr::runtime::CelValue> findValue(absl::string_view name,
                                                                Protobuf::Arena* arena);
  CAPIStatus serializeStringValue(Filters::Common::Expr::CelValue value, std::string* result);

  const FilterConfigSharedPtr config_;
  Dso::HttpFilterDsoPtr dynamic_lib_;

  // save temp values for fetching request attributes in the later phase,
  // like getting request size
  Http::RequestHeaderMap* request_headers_{nullptr};
  Http::RequestTrailerMap* request_trailers_{nullptr};

  HttpRequestInternal* req_{nullptr};

  // The state of the filter on both the encoding and decoding side.
  // They are stored in HttpRequestInternal since Go need to read them,
  // And it's safe to read them before onDestroy in C++ side.
  DecodingProcessorState& decoding_state_;
  EncodingProcessorState& encoding_state_;

  Event::Dispatcher* dispatcher_{nullptr};
  std::thread::id worker_thread_id_;

  // Set once a plugin panic is continued (panic_policy CONTINUE), possibly from a Go thread. From
  // then on the plugin is not called again for this stream, except to destroy it.
  std::atomic<bool> bypass_go_{false};

  // mutex_ has three distinct roles:
  //
  // 1. Serialises off-thread Go callers that write to req_->strValue (getStringValue,
  //    getDynamicMetadata, getStringFilterState, getStringProperty, getSecret) so that
  //    concurrent goroutines do not corrupt the per-request scratch buffer.
  //
  // 2. Stalls onDestroy() against off-thread CAPI methods that inline-dereference
  //    Envoy-owned objects whose lifetime is tied to the parent stream rather than to the
  //    Filter (getHeader, copyHeaders, copyTrailers, getIntegerValue). The Filter itself is
  //    kept alive across any cgo call by the shared_ptr taken at the cgo wrapper layer
  //    (see cgo.cc), but the stream's HeaderMap / TrailerMap / StreamInfo are not. The
  //    fence is two-sided: those off-thread CAPI methods hold mutex_ across their
  //    dereference, and onDestroy() re-acquires mutex_ once before letting the worker
  //    thread return. The worker therefore blocks on mutex_ until every in-flight
  //    off-thread reader has unwound, which prevents it from progressing into
  //    deferredDelete(stream) (and the eventual stream / header-map free) while a Go
  //    goroutine is still mid-deref. The atomic flag alone is not sufficient for this:
  //    once onDestroy has set it the off-thread caller can already be past its own check
  //    and committed to the deref, so the lock acquisition in onDestroy is what actually
  //    serialises the two sides.
  //
  // 3. Fences the destroy check and the post to the worker thread in postToWorker(). A Go
  //    thread that has seen the filter as not destroyed must be able to post before the
  //    worker thread, and its dispatcher, can go away. onDestroy() waits on mutex_ for it.
  //
  // For roles 1 and 2 only off-thread callers take mutex_ (see offThreadMutex()). On the worker
  // thread, onDestroy() cannot run concurrently with a CAPI call, and the Go side already
  // serialises every req_->strValue writer under httpRequest.mutex. postToWorker() always takes
  // it, as it does not know which thread it is on; it must not be called with mutex_ held.
  //
  // The bare destroy-flag check (`if (hasDestroyed()) return CAPIFilterIsDestroy;`) does
  // NOT require this mutex; see has_destroyed_ below. CAPI methods whose only Envoy-side
  // work is either Filter-owned (e.g. doDataList buffers) or runs inline on the worker thread
  // (under isThreadSafe()) do not need to take mutex_ at all.
  Thread::MutexBasicLockable mutex_{};
  // Set exactly once by onDestroy() while holding mutex_ (acq_rel exchange), read lock-free
  // by hasDestroyed() (acquire load) from any thread. Concurrent cgo callers from Go bail
  // out with CAPIFilterIsDestroy as soon as they observe the store. The Filter itself is
  // kept alive across any cgo call by the shared_ptr taken at the cgo wrapper layer (see
  // cgo.cc), so observing a false-then-true transition during a call is benign for
  // Filter-owned state. For Envoy-stream-owned state, the lock-free observation is not
  // sufficient on its own: see the role-2 explanation on mutex_ above for how the
  // worker-stall fence (mutex_ acquired in onDestroy() and across the off-thread deref)
  // closes the lifetime gap.
  std::atomic<bool> has_destroyed_{false};
};

// NOLINTNEXTLINE(readability-identifier-naming)
struct httpConfigInternal : httpConfig {
  std::weak_ptr<FilterConfig> config_;
  // NOLINTNEXTLINE(readability-identifier-naming)
  httpConfigInternal(std::weak_ptr<FilterConfig> c) { config_ = c; }
  const std::weak_ptr<FilterConfig>& weakFilterConfig() const { return config_; }
};

} // namespace Golang
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
