#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <tuple>
#include <vector>

#include "envoy/buffer/buffer.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/grpc/status.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/network/address.h"
#include "envoy/router/string_accessor.h"
#include "envoy/server/filter_config.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/tracing/trace_reason.h"
#include "envoy/upstream/retry.h"

#include "source/common/common/macros.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"

#include "test/config/utility.h"
#include "test/integration/fake_upstream.h"
#include "test/integration/filters/add_header_filter.pb.h"
#include "test/integration/filters/common.h"
#include "test/integration/filters/repick_cluster_filter.h"
#include "test/integration/filters/test_filters.pb.h"
#include "test/integration/http_integration.h"
#include "test/integration/test_host_predicate.pb.h"
#include "test/mocks/http/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/registry.h"
#include "test/test_common/utility.h"

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

constexpr absl::string_view EcdsClusterName = "ecds_cluster";
constexpr absl::string_view Ecds2ClusterName = "ecds2_cluster";
constexpr absl::string_view expected_types[] = {
    "type.googleapis.com/envoy.admin.v3.BootstrapConfigDump",
    "type.googleapis.com/envoy.admin.v3.ClustersConfigDump",
    "type.googleapis.com/envoy.admin.v3.EcdsConfigDump",
    "type.googleapis.com/envoy.admin.v3.ListenersConfigDump",
    "type.googleapis.com/envoy.admin.v3.ScopedRoutesConfigDump",
    "type.googleapis.com/envoy.admin.v3.RoutesConfigDump",
    "type.googleapis.com/envoy.admin.v3.SecretsConfigDump"};

using HttpFilterProto =
    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter;
using testing::ElementsAre;
using testing::Eq;
using testing::Ge;
using testing::HasSubstr;
using testing::Not;

class FilterCallTracker {
public:
  static void reset() {
    absl::MutexLock lock(mutex());
    traceVector().clear();
    selectedHostsVector().clear();
  }

  static void record(absl::string_view event) {
    absl::MutexLock lock(mutex());
    traceVector().emplace_back(event);
  }

  static std::vector<std::string> trace() {
    absl::MutexLock lock(mutex());
    return traceVector();
  }

  static void recordSelectedHost(absl::string_view host) {
    absl::MutexLock lock(mutex());
    selectedHostsVector().emplace_back(host);
  }

  static std::vector<std::string> selectedHosts() {
    absl::MutexLock lock(mutex());
    return selectedHostsVector();
  }

private:
  static absl::Mutex& mutex() { MUTABLE_CONSTRUCT_ON_FIRST_USE(absl::Mutex); }
  static std::vector<std::string>& traceVector() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex()) {
    MUTABLE_CONSTRUCT_ON_FIRST_USE(std::vector<std::string>);
  }
  static std::vector<std::string>& selectedHostsVector() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex()) {
    MUTABLE_CONSTRUCT_ON_FIRST_USE(std::vector<std::string>);
  }
};

class DownstreamResponseModifyingEncoderFilter : public Http::PassThroughEncoderFilter {
public:
  static constexpr absl::string_view BodySuffix = " [downstream-encoded]";

  Http::LocalErrorStatus onLocalReply(const LocalReplyData&) override {
    saw_on_local_reply_ = true;
    return Http::LocalErrorStatus::Continue;
  }

  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                          bool end_stream) override {
    FilterCallTracker::record("downstream:encodeHeaders");
    headers.addCopy(Http::LowerCaseString("x-downstream-encoder-modified"), "yes");
    if (saw_on_local_reply_) {
      headers.addCopy(Http::LowerCaseString("x-downstream-saw-on-local-reply"), "yes");
    }
    if (!end_stream && headers.ContentLength() != nullptr) {
      uint64_t len = 0;
      if (absl::SimpleAtoi(headers.getContentLengthValue(), &len)) {
        headers.setContentLength(len + BodySuffix.size());
      }
    }
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override {
    FilterCallTracker::record("downstream:encodeData");
    if (end_stream) {
      data.add(BodySuffix);
    }
    return Http::FilterDataStatus::Continue;
  }

private:
  bool saw_on_local_reply_{false};
};

class DownstreamResponseModifyingEncoderFilterFactory
    : public Server::Configuration::NamedHttpFilterConfigFactory {
public:
  std::string name() const override { return "downstream-response-modifying-encoder-filter"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<test::integration::filters::DownstreamResponseModifyingFilterConfig>();
  }

  absl::StatusOr<Http::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&, const std::string&,
                               Server::Configuration::FactoryContext&) override {
    return [](Http::FilterChainFactoryCallbacks& callbacks) -> void {
      callbacks.addStreamEncoderFilter(
          std::make_shared<DownstreamResponseModifyingEncoderFilter>());
    };
  }
};

Registry::RegisterFactory<DownstreamResponseModifyingEncoderFilterFactory,
                          Server::Configuration::NamedHttpFilterConfigFactory>
    register_downstream_response_modifying_encoder_filter_;

class UpstreamResponseModifyingEncoderFilter
    : public Http::PassThroughEncoderFilter,
      public std::enable_shared_from_this<UpstreamResponseModifyingEncoderFilter> {
public:
  static constexpr absl::string_view BodySuffix = " [upstream-encoded]";

  // Per-test knobs. `max_action_attempts_` limits the status rewrite and chained local reply
  // actions to the first N attempts (-1 means every attempt). `async_pause_attempts_` pauses the
  // response on the first N attempts and resumes it from a posted dispatcher callback.
  static inline std::atomic<int> total_attempts_{0};
  static inline std::atomic<int> max_action_attempts_{-1};
  static inline std::atomic<int> rewrite_status_code_{0};
  static inline std::atomic<int> chained_local_reply_code_{0};
  static inline std::atomic<int> async_pause_attempts_{0};

  static void resetState() {
    total_attempts_ = 0;
    max_action_attempts_ = -1;
    rewrite_status_code_ = 0;
    chained_local_reply_code_ = 0;
    async_pause_attempts_ = 0;
  }

  UpstreamResponseModifyingEncoderFilter() : attempt_(++total_attempts_) {}

  bool shouldPerformAction() const {
    const int max_attempts = max_action_attempts_.load();
    return max_attempts < 0 || attempt_ <= max_attempts;
  }

  void onDestroy() override { destroyed_ = true; }

  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers,
                                          bool end_stream) override {
    if (chained_local_reply_code_.load() > 0 && shouldPerformAction()) {
      encoder_callbacks_->sendLocalReply(static_cast<Http::Code>(chained_local_reply_code_.load()),
                                         "encoder override reply", nullptr, std::nullopt,
                                         "upstream_chained_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    }

    if (rewrite_status_code_.load() > 0 && shouldPerformAction()) {
      headers.setStatus(rewrite_status_code_.load());
    }

    if (async_pause_attempts_.load() > 0 && attempt_ <= async_pause_attempts_.load()) {
      // Pause the response and resume it from a posted dispatcher callback. For a header-only
      // response, resume here; otherwise wait for the full body to be buffered in encodeData().
      latched_headers_ = &headers;
      if (end_stream) {
        encoder_callbacks_->dispatcher().post([weak_self = weak_from_this()]() {
          auto self = weak_self.lock();
          if (self == nullptr || self->destroyed_) {
            return;
          }
          self->latched_headers_->addCopy(Http::LowerCaseString("x-async-encoder-resumed"), "yes");
          self->latched_headers_->addCopy(Http::LowerCaseString("x-upstream-encoder-modified"),
                                          "yes");
          self->encoder_callbacks_->continueEncoding();
        });
      }
      return Http::FilterHeadersStatus::StopIteration;
    }

    headers.addCopy(Http::LowerCaseString("x-upstream-encoder-modified"), "yes");
    if (!end_stream && headers.ContentLength() != nullptr) {
      uint64_t len = 0;
      if (absl::SimpleAtoi(headers.getContentLengthValue(), &len)) {
        headers.setContentLength(len + BodySuffix.size());
      }
    }
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus encodeData(Buffer::Instance& data, bool end_stream) override {
    if (async_pause_attempts_.load() > 0 && attempt_ <= async_pause_attempts_.load()) {
      if (end_stream && !async_resume_posted_) {
        async_resume_posted_ = true;
        encoder_callbacks_->dispatcher().post([weak_self = weak_from_this()]() {
          auto self = weak_self.lock();
          if (self == nullptr || self->destroyed_) {
            return;
          }
          self->latched_headers_->addCopy(Http::LowerCaseString("x-async-encoder-resumed"), "yes");
          self->latched_headers_->addCopy(Http::LowerCaseString("x-upstream-encoder-modified"),
                                          "yes");
          self->encoder_callbacks_->modifyEncodingBuffer(
              [](Buffer::Instance& buffer) { buffer.add(BodySuffix); });
          if (self->latched_headers_->ContentLength() != nullptr) {
            self->latched_headers_->setContentLength(
                self->encoder_callbacks_->encodingBuffer()->length());
          }
          self->encoder_callbacks_->continueEncoding();
        });
      }
      return Http::FilterDataStatus::StopIterationAndBuffer;
    }

    if (end_stream) {
      data.add(BodySuffix);
    }
    return Http::FilterDataStatus::Continue;
  }

  const int attempt_;
  bool destroyed_{false};
  bool async_resume_posted_{false};
  Http::ResponseHeaderMap* latched_headers_{};
};

class UpstreamResponseModifyingEncoderFilterFactory
    : public Server::Configuration::UpstreamHttpFilterConfigFactory {
public:
  std::string name() const override { return "upstream-response-modifying-encoder-filter"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<test::integration::filters::UpstreamResponseModifyingFilterConfig>();
  }

  absl::StatusOr<Http::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&, const std::string&,
                               Server::Configuration::UpstreamFactoryContext&) override {
    return [](Http::FilterChainFactoryCallbacks& callbacks) -> void {
      callbacks.addStreamEncoderFilter(std::make_shared<UpstreamResponseModifyingEncoderFilter>());
    };
  }
};

Registry::RegisterFactory<UpstreamResponseModifyingEncoderFilterFactory,
                          Server::Configuration::UpstreamHttpFilterConfigFactory>
    register_upstream_response_modifying_encoder_filter_;

class UpstreamConfigurableLocalReplyFilter
    : public Http::PassThroughFilter,
      public Http::UpstreamCallbacks,
      public std::enable_shared_from_this<UpstreamConfigurableLocalReplyFilter> {
public:
  static inline std::atomic<int> total_attempts_{0};
  static inline std::atomic<int> fail_attempts_{-1};
  static inline std::atomic<int> on_host_selected_code_{0};

  static void resetState(int fail_attempts = -1, int on_host_selected_code = 0) {
    total_attempts_ = 0;
    fail_attempts_ = fail_attempts;
    on_host_selected_code_ = on_host_selected_code;
    UpstreamResponseModifyingEncoderFilter::resetState();
    FilterCallTracker::reset();
  }

  class AttemptNumberObject : public StreamInfo::FilterState::Object {
  public:
    explicit AttemptNumberObject(int attempt) : attempt_(attempt) {}
    const int attempt_;
  };

  explicit UpstreamConfigurableLocalReplyFilter(std::string filter_name = "")
      : filter_name_(std::move(filter_name)) {}

  bool shouldFail() const {
    if (!target_filter_.empty() && target_filter_ != filter_name_) {
      return false;
    }
    const int max_fails = fail_attempts_.load();
    return max_fails < 0 || attempt_ <= max_fails;
  }

  void onDestroy() override { destroyed_ = true; }

  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers, bool) override {
    if (!filter_name_.empty()) {
      FilterCallTracker::record(absl::StrCat(filter_name_, ":decodeHeaders"));
      headers.appendCopy(Http::LowerCaseString("x-upstream-decode-order"), filter_name_);
    }
    const auto target_header = headers.get(Http::LowerCaseString("x-local-reply-target-filter"));
    if (!target_header.empty()) {
      target_filter_ = std::string(target_header[0]->value().getStringView());
    }
    const auto phase_header = headers.get(Http::LowerCaseString("x-local-reply-phase"));
    if (!phase_header.empty()) {
      phase_ = std::string(phase_header[0]->value().getStringView());
    }
    const auto location_header = headers.get(Http::LowerCaseString("x-local-reply-location"));
    if (!location_header.empty()) {
      location_ = std::string(location_header[0]->value().getStringView());
    }
    const auto status_header = headers.get(Http::LowerCaseString("x-local-reply-status"));
    if (!status_header.empty()) {
      uint32_t code = 0;
      if (absl::SimpleAtoi(status_header[0]->value().getStringView(), &code)) {
        status_code_ = static_cast<Http::Code>(code);
      }
    }
    if (phase_ == "decode-headers" && shouldFail()) {
      std::function<void(Http::ResponseHeaderMap&)> modify_headers;
      if (!location_.empty()) {
        modify_headers = [location = location_](Http::ResponseHeaderMap& response_headers) {
          response_headers.setLocation(location);
        };
      }
      decoder_callbacks_->sendLocalReply(status_code_, "upstream local reply", modify_headers,
                                         std::nullopt, "upstream_decode_headers_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    }
    if (phase_ == "async-decode-headers" && shouldFail()) {
      postAsyncLocalReply("upstream_async_decode_headers_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    }
    if (phase_ == "decode-headers-grpc" && shouldFail()) {
      decoder_callbacks_->sendLocalReply(Http::Code::ServiceUnavailable, "upstream grpc reject",
                                         nullptr, Grpc::Status::WellKnownGrpcStatus::Unavailable,
                                         "upstream_grpc_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    }
    if (phase_ == "decode-headers-head" && shouldFail()) {
      decoder_callbacks_->sendLocalReply(status_code_, "head error body", nullptr, std::nullopt,
                                         "upstream_head_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    }
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus decodeData(Buffer::Instance&, bool) override {
    if (!filter_name_.empty()) {
      FilterCallTracker::record(absl::StrCat(filter_name_, ":decodeData"));
    }
    if (phase_ == "decode-data" && shouldFail()) {
      decoder_callbacks_->sendLocalReply(status_code_, "upstream local reply", nullptr,
                                         std::nullopt, "upstream_decode_data_local_reply");
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    if (phase_ == "async-decode-data" && shouldFail()) {
      if (!async_posted_) {
        async_posted_ = true;
        postAsyncLocalReply("upstream_async_decode_data_local_reply");
      }
      return Http::FilterDataStatus::StopIterationAndBuffer;
    }
    return Http::FilterDataStatus::Continue;
  }
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    if (!filter_name_.empty()) {
      FilterCallTracker::record(absl::StrCat(filter_name_, ":decodeTrailers"));
    }
    if (phase_ == "decode-trailers" && shouldFail()) {
      decoder_callbacks_->sendLocalReply(status_code_, "upstream local reply", nullptr,
                                         std::nullopt, "upstream_decode_trailers_local_reply");
      return Http::FilterTrailersStatus::StopIteration;
    }
    return Http::FilterTrailersStatus::Continue;
  }
  void decodeComplete() override {
    if (!filter_name_.empty()) {
      FilterCallTracker::record(absl::StrCat(filter_name_, ":decodeComplete"));
    }
  }
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    decoder_callbacks_ = &callbacks;
    if (auto cb = decoder_callbacks_->upstreamCallbacks(); cb) {
      cb->addUpstreamCallbacks(*this);
      auto& filter_state = cb->upstreamStreamInfo().filterState();
      const auto* existing =
          filter_state->getDataReadOnly<AttemptNumberObject>("test.upstream_attempt_number");
      if (existing != nullptr) {
        attempt_ = existing->attempt_;
        first_in_chain_ = false;
      } else {
        attempt_ = ++total_attempts_;
        first_in_chain_ = true;
        filter_state->setData("test.upstream_attempt_number",
                              std::make_shared<AttemptNumberObject>(attempt_),
                              StreamInfo::FilterState::LifeSpan::FilterChain);
      }
    } else {
      attempt_ = ++total_attempts_;
      first_in_chain_ = true;
    }
  }

  // Http::StreamEncoderFilter
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers, bool) override {
    if (!filter_name_.empty()) {
      FilterCallTracker::record(absl::StrCat(filter_name_, ":encodeHeaders"));
      headers.appendCopy(Http::LowerCaseString("x-upstream-encode-order"), filter_name_);
    }
    if (phase_ == "encode-headers" && shouldFail()) {
      std::function<void(Http::ResponseHeaderMap&)> modify_headers;
      if (!location_.empty()) {
        modify_headers = [location = location_](Http::ResponseHeaderMap& response_headers) {
          response_headers.setLocation(location);
        };
      }
      encoder_callbacks_->sendLocalReply(status_code_, "upstream local reply", modify_headers,
                                         std::nullopt, "upstream_encode_headers_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    }
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus encodeData(Buffer::Instance&, bool) override {
    if (!filter_name_.empty()) {
      FilterCallTracker::record(absl::StrCat(filter_name_, ":encodeData"));
    }
    if (phase_ == "encode-data" && shouldFail()) {
      encoder_callbacks_->sendLocalReply(status_code_, "upstream local reply", nullptr,
                                         std::nullopt, "upstream_encode_data_local_reply");
      return Http::FilterDataStatus::StopIterationNoBuffer;
    }
    return Http::FilterDataStatus::Continue;
  }

  // Http::UpstreamCallbacks
  void onHostSelected(const Upstream::HostDescriptionConstSharedPtr& host) override {
    if (first_in_chain_ && host != nullptr && host->address() != nullptr) {
      FilterCallTracker::recordSelectedHost(host->address()->asString());
    }
    if (on_host_selected_code_.load() > 0 && shouldFail()) {
      decoder_callbacks_->sendLocalReply(static_cast<Http::Code>(on_host_selected_code_.load()),
                                         "upstream local reply", nullptr, std::nullopt,
                                         "upstream_on_host_selected_local_reply");
    }
  }
  void onUpstreamConnectionEstablished() override {}

  // Sends a local reply from a posted dispatcher callback, i.e. outside of any decoder filter
  // callback, which exercises FilterManager::sendLocalReplyViaFilterChain().
  void postAsyncLocalReply(absl::string_view details) {
    decoder_callbacks_->dispatcher().post(
        [weak_self = weak_from_this(), details = std::string(details)]() {
          auto self = weak_self.lock();
          if (self == nullptr || self->destroyed_) {
            return;
          }
          self->decoder_callbacks_->sendLocalReply(self->status_code_, "upstream local reply",
                                                   nullptr, std::nullopt, details);
        });
  }

  const std::string filter_name_;
  int attempt_{0};
  bool first_in_chain_{true};
  bool destroyed_{false};
  bool async_posted_{false};
  std::string target_filter_;
  std::string phase_;
  // Location header value that local replies add when set.
  std::string location_;
  Http::Code status_code_{Http::Code::ServiceUnavailable};
};

class UpstreamConfigurableLocalReplyFilterFactory
    : public Server::Configuration::UpstreamHttpFilterConfigFactory {
public:
  std::string name() const override { return "upstream-configurable-local-reply-filter"; }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<
        test::integration::filters::UpstreamConfigurableLocalReplyFilterConfig>();
  }

  absl::StatusOr<Http::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&, const std::string&,
                               Server::Configuration::UpstreamFactoryContext&) override {
    return [this](Http::FilterChainFactoryCallbacks& callbacks) -> void {
      // Filters configured under a custom name (e.g. "chain-filter-b") record their callbacks in
      // FilterCallTracker so tests can assert on cross-filter ordering.
      const absl::string_view config_name = callbacks.filterConfigName();
      callbacks.addStreamFilter(std::make_shared<UpstreamConfigurableLocalReplyFilter>(
          config_name == name() ? std::string() : std::string(config_name)));
    };
  }
};

Registry::RegisterFactory<UpstreamConfigurableLocalReplyFilterFactory,
                          Server::Configuration::UpstreamHttpFilterConfigFactory>
    register_upstream_configurable_local_reply_filter_;

// RetryHostPredicate that rejects any host previously recorded via onHostAttempted().
class ExcludeAttemptedHostsTestPredicate : public Upstream::RetryHostPredicate {
public:
  bool shouldSelectAnotherHost(const Upstream::Host& candidate_host) override {
    return attempted_host_addresses_.contains(candidate_host.address()->asString());
  }

  void onHostAttempted(Upstream::HostDescriptionConstSharedPtr attempted_host) override {
    if (attempted_host != nullptr && attempted_host->address() != nullptr) {
      attempted_host_addresses_.insert(attempted_host->address()->asString());
    }
  }

private:
  absl::flat_hash_set<std::string> attempted_host_addresses_;
};

class ExcludeAttemptedHostsTestPredicateFactory : public Upstream::RetryHostPredicateFactory {
public:
  std::string name() const override { return "envoy.test.exclude_attempted_hosts_predicate"; }

  Upstream::RetryHostPredicateSharedPtr createHostPredicate(const Protobuf::Message&,
                                                            uint32_t) override {
    return std::make_shared<ExcludeAttemptedHostsTestPredicate>();
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<::test::integration::TestHostPredicate>();
  }
};

Registry::RegisterFactory<ExcludeAttemptedHostsTestPredicateFactory,
                          Upstream::RetryHostPredicateFactory>
    register_exclude_attempted_hosts_test_predicate_;

class UpstreamHttpFilterIntegrationTestBase : public HttpIntegrationTest {
public:
  UpstreamHttpFilterIntegrationTestBase(Network::Address::IpVersion version,
                                        bool use_router_filters)
      : HttpIntegrationTest(Http::CodecType::HTTP2, version),
        use_router_filters_(use_router_filters) {
    setUpstreamProtocol(Http::CodecType::HTTP2);
    skip_tag_extraction_rule_check_ = true;
    autonomous_upstream_ = true;
    UpstreamConfigurableLocalReplyFilter::resetState();
  }

  ~UpstreamHttpFilterIntegrationTestBase() override {
    UpstreamConfigurableLocalReplyFilter::resetState();
  }

  void addStaticClusterFilter(const HttpFilterProto& config) {
    config_helper_.addConfigModifier([config](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      ConfigHelper::HttpProtocolOptions protocol_options =
          MessageUtil::anyConvert<ConfigHelper::HttpProtocolOptions>(
              (*cluster->mutable_typed_extension_protocol_options())
                  ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]);
      *protocol_options.add_http_filters() = config;
      std::ignore = (*cluster->mutable_typed_extension_protocol_options())
                        ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                            .PackFrom(protocol_options);
    });
  }

  void addStaticRouterFilter(const HttpFilterProto& config) {
    config_helper_.addConfigModifier(
        [config](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) -> void {
          HttpFilterProto& router_filter = *hcm.mutable_http_filters()->rbegin();
          ASSERT_EQ(router_filter.name(), "envoy.filters.http.router");
          envoy::extensions::filters::http::router::v3::Router router;
          std::ignore = router_filter.typed_config().UnpackTo(&router);
          *router.add_upstream_http_filters() = config;
          std::ignore = router_filter.mutable_typed_config()->PackFrom(router);
        });
  }

  HttpFilterProto getAddHeaderFilterConfig(const std::string& name, const std::string& key,
                                           const std::string& value, bool disabled = false) {
    HttpFilterProto filter_config;
    filter_config.set_name(name);
    auto configuration = test::integration::filters::AddHeaderFilterConfig();
    configuration.set_header_key(key);
    configuration.set_header_value(value);
    filter_config.set_disabled(disabled);
    std::ignore = filter_config.mutable_typed_config()->PackFrom(configuration);
    return filter_config;
  }

  HttpFilterProto getCodecFilterConfig() {
    HttpFilterProto filter_config;
    filter_config.set_name("envoy.filters.http.upstream_codec");
    auto configuration = envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec();
    std::ignore = filter_config.mutable_typed_config()->PackFrom(configuration);
    return filter_config;
  }

  void addStaticFilter(const std::string& name, const std::string& key, const std::string& value) {
    if (useRouterFilters()) {
      addStaticRouterFilter(getAddHeaderFilterConfig(name, key, value));
    } else {
      addStaticClusterFilter(getAddHeaderFilterConfig(name, key, value));
    }
  }

  void addCodecRouterFilter() { addStaticRouterFilter(getCodecFilterConfig()); }

  void addCodecClusterFilter() { addStaticClusterFilter(getCodecFilterConfig()); }

  void addCodecFilter() {
    if (useRouterFilters()) {
      addCodecRouterFilter();
    } else {
      addCodecClusterFilter();
    }
  }

  bool useRouterFilters() const { return use_router_filters_; }

  void expectHeaderKeyAndValue(std::unique_ptr<Http::RequestHeaderMap>& headers,
                               const std::string value) {
    expectHeaderKeyAndValue(headers, default_header_key_, value);
  }

  void expectHeaderKeyAndValue(std::unique_ptr<Http::RequestHeaderMap>& headers,
                               const std::string key, const std::string value) {
    auto header = headers->get(Http::LowerCaseString(key));
    ASSERT_FALSE(header.empty());
    EXPECT_EQ(value, header[0]->value().getStringView());
  }

  std::unique_ptr<Http::RequestHeaderMap> sendRequestAndGetHeaders() {
    codec_client_ = makeHttpConnection(lookupPort("http"));
    IntegrationStreamDecoderPtr response =
        codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    EXPECT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    auto upstream_headers =
        reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
    EXPECT_TRUE(upstream_headers != nullptr);
    cleanupUpstreamAndDownstream();
    return upstream_headers;
  }

  void addStaticNoConfigFilter(const std::string& name) {
    HttpFilterProto filter_config;
    filter_config.set_name(name);
    std::ignore = filter_config.mutable_typed_config()->PackFrom(Envoy::Protobuf::Struct());
    if (useRouterFilters()) {
      addStaticRouterFilter(filter_config);
    } else {
      addStaticClusterFilter(filter_config);
    }
  }

  template <typename ProtoConfig>
  void addStaticTypedConfigFilter(const std::string& name, const ProtoConfig& config) {
    HttpFilterProto filter_config;
    filter_config.set_name(name);
    std::ignore = filter_config.mutable_typed_config()->PackFrom(config);
    if (useRouterFilters()) {
      addStaticRouterFilter(filter_config);
    } else {
      addStaticClusterFilter(filter_config);
    }
  }

  bool use_router_filters_{false};
  const std::string default_header_key_ = "header-key";
  const std::string default_header_value_ = "default-value";
};

// Configures a retry policy on the default route. `retriable_status_codes` is only consulted
// with `retry_on: retriable-status-codes`.
void addRouteRetryPolicy(ConfigHelper& config_helper, const std::string& retry_on,
                         uint32_t num_retries,
                         const std::vector<uint32_t>& retriable_status_codes = {}) {
  config_helper.addConfigModifier(
      [retry_on, num_retries, retriable_status_codes](
          envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) {
        auto* retry_policy = hcm.mutable_route_config()
                                 ->mutable_virtual_hosts(0)
                                 ->mutable_routes(0)
                                 ->mutable_route()
                                 ->mutable_retry_policy();
        retry_policy->set_retry_on(retry_on);
        retry_policy->mutable_num_retries()->set_value(num_retries);
        for (const uint32_t code : retriable_status_codes) {
          retry_policy->add_retriable_status_codes(code);
        }
      });
}

// Returns request headers that instruct UpstreamConfigurableLocalReplyFilter to send a local reply
// with `status` in `phase`.
Http::TestRequestHeaderMapImpl localReplyHeaders(absl::string_view method, absl::string_view phase,
                                                 absl::string_view status) {
  return Http::TestRequestHeaderMapImpl{{":method", std::string(method)},
                                        {":path", "/"},
                                        {":scheme", "https"},
                                        {":authority", "host"},
                                        {"x-local-reply-phase", std::string(phase)},
                                        {"x-local-reply-status", std::string(status)}};
}

class StaticRouterOrClusterFiltersIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>>,
      public UpstreamHttpFilterIntegrationTestBase {
public:
  StaticRouterOrClusterFiltersIntegrationTest()
      : UpstreamHttpFilterIntegrationTestBase(std::get<0>(GetParam()), std::get<1>(GetParam())) {}

  // Returns the value of the counter `name`, or 0 if it was never created. Response code stats
  // are only created once they are charged.
  uint64_t counterValueOrZero(const std::string& name) {
    Stats::CounterSharedPtr counter = test_server_->counter(name);
    return counter == nullptr ? 0 : counter->value();
  }

  // Adds UpstreamResponseModifyingEncoderFilter to the upstream filter chain.
  void addUpstreamResponseModifyingFilter() {
    addStaticTypedConfigFilter("upstream-response-modifying-encoder-filter",
                               test::integration::filters::UpstreamResponseModifyingFilterConfig());
  }

  // Adds UpstreamConfigurableLocalReplyFilter to the upstream filter chain under `name`.
  void addUpstreamConfigurableLocalReplyFilter(
      const std::string& name = "upstream-configurable-local-reply-filter") {
    addStaticTypedConfigFilter(
        name, test::integration::filters::UpstreamConfigurableLocalReplyFilterConfig());
  }

  void prependDownstreamResponseModifyingFilter() {
    config_helper_.prependFilter(R"EOF(
name: downstream-response-modifying-encoder-filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.DownstreamResponseModifyingFilterConfig
)EOF");
  }

  // Sends a POST with body and trailers. On attempt 1 the upstream filter sends a 503 local reply
  // in `phase` ("decode-data" or "decode-trailers") after the request headers already reached the
  // backend. Verifies that the in-flight backend stream is reset and that the retry replays the
  // headers, body and trailers to a new backend stream.
  void testLocalReplyResetsUpstreamAndRetryReplaysRequest(const std::string& phase) {
    autonomous_upstream_ = false;
    addRouteRetryPolicy(config_helper_, "5xx", 2);
    UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
    addUpstreamConfigurableLocalReplyFilter();
    addCodecFilter();
    initialize();

    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto encoder_decoder = codec_client_->startRequest(localReplyHeaders("POST", phase, "503"));
    IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);

    // Attempt 1: the request headers pass the upstream filter chain and reach the backend.
    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    FakeStreamPtr first_attempt;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, first_attempt));
    ASSERT_TRUE(first_attempt->waitForHeadersComplete());

    codec_client_->sendData(encoder_decoder.first, "request body", false);
    if (phase == "decode-trailers") {
      // The body passes the upstream filter and reaches the backend before the local reply.
      ASSERT_TRUE(first_attempt->waitForData(*dispatcher_, "request body"));
    }
    Http::TestRequestTrailerMapImpl request_trailers{{"x-request-trailer", "val"}};
    codec_client_->sendTrailers(encoder_decoder.first, request_trailers);

    // The upstream filter local reply resets the in-flight backend stream.
    ASSERT_TRUE(first_attempt->waitForReset());

    // Attempt 2: the router replays headers, body and trailers on a new backend stream.
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
    EXPECT_EQ("POST", upstream_request_->headers().getMethodValue());
    EXPECT_EQ("request body", upstream_request_->body().toString());
    ASSERT_NE(nullptr, upstream_request_->trailers());
    EXPECT_THAT(*upstream_request_->trailers(), ContainsHeader("x-request-trailer", "val"));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
    upstream_request_->encodeData(10, true);

    ASSERT_TRUE(response->waitForEndStream());
    ASSERT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    EXPECT_EQ(10U, response->body().size());
    EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
    test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

    cleanupUpstreamAndDownstream();
  }
};

TEST_P(StaticRouterOrClusterFiltersIntegrationTest, BasicSuccess) {
  addStaticFilter("envoy.test.add_header_upstream", default_header_key_, default_header_value_);
  addCodecFilter();
  initialize();

  auto headers = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers, default_header_key_, default_header_value_);
}

TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       ClusterUpstreamFiltersOverrideRouterUpstreamFilters) {
  // If both cluster and router upstream filters are set, only the cluster ones are applied.
  addStaticRouterFilter(
      getAddHeaderFilterConfig("envoy.test.add_header_upstream", "x-test-router", "aa"));
  addCodecRouterFilter();
  addStaticClusterFilter(
      getAddHeaderFilterConfig("envoy.test.add_header_upstream", "x-test-cluster", "bb"));
  addCodecClusterFilter();
  initialize();

  auto headers = sendRequestAndGetHeaders();
  EXPECT_THAT(*headers, Not(ContainsHeader("x-test-router", "aa")));
  EXPECT_THAT(*headers, ContainsHeader("x-test-cluster", "bb"));
}

TEST_P(StaticRouterOrClusterFiltersIntegrationTest, ClusterUpstreamFiltersDisabled) {
  addStaticRouterFilter(
      getAddHeaderFilterConfig("envoy.test.add_header_upstream", "x-test-router", "aa", true));
  addCodecRouterFilter();
  initialize();

  auto headers = sendRequestAndGetHeaders();
  EXPECT_THAT(*headers, Not(ContainsHeader("x-test-router", "aa")));
}

TEST_P(StaticRouterOrClusterFiltersIntegrationTest, RouterUpstreamFiltersDisabled) {
  addStaticClusterFilter(
      getAddHeaderFilterConfig("envoy.test.add_header_upstream", "x-test-cluster", "bb", true));
  addCodecClusterFilter();
  initialize();

  auto headers = sendRequestAndGetHeaders();
  EXPECT_THAT(*headers, Not(ContainsHeader("x-test-cluster", "bb")));
}

TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       AsyncClientUsesClusterFiltersButNotRouterFilters) {
  // This filter intercepts the downstream request and reissues it via AsyncClient,
  // which should bypass the main filter chain and should use cluster upstream filters.
  config_helper_.prependFilter(R"(
  name: "envoy.test.async_upstream"
  typed_config:
      "@type": "type.googleapis.com/test.integration.filters.AsyncUpstreamFilterConfig"
  )");
  addStaticFilter("envoy.test.add_header_upstream", default_header_key_, default_header_value_);
  addCodecFilter();
  initialize();

  auto headers = sendRequestAndGetHeaders();
  if (useRouterFilters()) {
    EXPECT_THAT(*headers, Not(ContainsHeader(default_header_key_, default_header_value_)));
  } else {
    EXPECT_THAT(*headers, ContainsHeader(default_header_key_, default_header_value_));
  }
}

TEST_P(StaticRouterOrClusterFiltersIntegrationTest, AsyncClientUpstreamLog) {
  const std::string log_path = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    envoy::extensions::access_loggers::file::v3::FileAccessLog file_log;
    file_log.set_path(log_path);
    file_log.mutable_log_format()->mutable_text_format_source()->set_inline_string(
        "%UPSTREAM_CLUSTER% %RESPONSE_CODE% %ACCESS_LOG_TYPE%\n");
    auto* log = bootstrap.mutable_cluster_manager()->add_async_client_upstream_log();
    log->set_name("file");
    std::ignore = log->mutable_typed_config()->PackFrom(file_log);
  });
  config_helper_.prependFilter(R"(
  name: "envoy.test.async_upstream"
  typed_config:
      "@type": "type.googleapis.com/test.integration.filters.AsyncUpstreamFilterConfig"
  )");
  initialize();

  sendRequestAndGetHeaders();
  EXPECT_EQ(waitForAccessLog(log_path), "cluster_0 200 UpstreamEnd");
}

TEST_P(StaticRouterOrClusterFiltersIntegrationTest, TwoFilters) {
  addStaticFilter("foo", default_header_key_, "value1");
  addStaticFilter("bar", default_header_key_, "value2");
  addCodecFilter();
  initialize();

  auto headers = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers, default_header_key_, "value1,value2");
}

// Verifies that an upstream filter calling sendLocalReply() from onHostSelected()
// (before decodeHeaders) correctly returns an error to the client without
// corrupting the connection state. Two requests on the same HTTP/2 connection
// (header-only + POST with body) prove the state machine handles early abort cleanly.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, OnHostSelectedLocalReply) {
  addStaticTypedConfigFilter("local-reply-during-host-selection",
                             test::integration::filters::LocalReplyDuringHostSelectionConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request 1: header-only GET — rejected during onHostSelected.
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response1->waitForEndStream());
  EXPECT_TRUE(response1->complete());
  EXPECT_EQ("403", response1->headers().getStatusValue());

  // Request 2: POST with body — rejected during onHostSelected, body must be drained cleanly.
  Http::TestRequestHeaderMapImpl post_headers{
      {":method", "POST"}, {":path", "/"}, {":scheme", "https"}, {":authority", "host"}};
  auto response2 = codec_client_->makeRequestWithBody(post_headers, "hello");
  EXPECT_TRUE(response2->waitForEndStream());
  EXPECT_TRUE(response2->complete());
  EXPECT_EQ("403", response2->headers().getStatusValue());

  // No upstream request was made — newStream() was never called.
  auto upstream_headers =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  EXPECT_TRUE(upstream_headers == nullptr);

  cleanupUpstreamAndDownstream();
}

// Verify that a local reply sent from onHostSelected is not retried when the route retry policy
// does not match the local reply status code.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, OnHostSelectedLocalReplyNoRetry) {
  addRouteRetryPolicy(config_helper_, "5xx", 3);
  addStaticTypedConfigFilter("local-reply-during-host-selection",
                             test::integration::filters::LocalReplyDuringHostSelectionConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("403", response->headers().getStatusValue());
  EXPECT_EQ(0UL, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());

  // No upstream connection was ever initiated — newStream() was never called on any attempt.
  auto upstream_headers =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  EXPECT_TRUE(upstream_headers == nullptr);

  cleanupUpstreamAndDownstream();
}

// Verify that a local reply sent from onHostSelected flows through Router::Filter and IS retried
// when the route retry policy matches the local reply status code.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, OnHostSelectedLocalReplyWithRetry) {
  addRouteRetryPolicy(config_helper_, "retriable-status-codes", 3, {403});
  addStaticTypedConfigFilter("local-reply-during-host-selection",
                             test::integration::filters::LocalReplyDuringHostSelectionConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("403", response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(3));
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry_limit_exceeded",
                               testing::Eq(1));

  // No upstream connection was ever initiated — newStream() was never called on any attempt.
  auto upstream_headers =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  EXPECT_TRUE(upstream_headers == nullptr);

  cleanupUpstreamAndDownstream();
}

// Verify that upstream decoder filter local replies in onHostSelected, decodeHeaders, decodeData,
// and decodeTrailers traverse earlier upstream encoder filters before reaching Router::Filter.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyModifiedByUpstreamEncoderFilter) {
  autonomous_allow_incomplete_streams_ = true;
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // 1. Local reply in onHostSelected.
  UpstreamConfigurableLocalReplyFilter::resetState(-1, 403);
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("403", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response1->body());

  // 2. Local reply in decodeHeaders.
  UpstreamConfigurableLocalReplyFilter::resetState();
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "400"));
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("400", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response2->body());

  // 3. Local reply in decodeData.
  UpstreamConfigurableLocalReplyFilter::resetState();
  auto response3 = codec_client_->makeRequestWithBody(
      localReplyHeaders("POST", "decode-data", "413"), "request body");
  ASSERT_TRUE(response3->waitForEndStream());
  ASSERT_TRUE(response3->complete());
  EXPECT_EQ("413", response3->headers().getStatusValue());
  EXPECT_THAT(response3->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response3->body());

  // 4. Local reply in decodeTrailers.
  UpstreamConfigurableLocalReplyFilter::resetState();
  auto encoder_decoder =
      codec_client_->startRequest(localReplyHeaders("POST", "decode-trailers", "422"));
  codec_client_->sendData(encoder_decoder.first, "request body", false);
  Http::TestRequestTrailerMapImpl request_trailers{{"x-request-trailer", "val"}};
  codec_client_->sendTrailers(encoder_decoder.first, request_trailers);
  auto& response4 = encoder_decoder.second;
  ASSERT_TRUE(response4->waitForEndStream());
  ASSERT_TRUE(response4->complete());
  EXPECT_EQ("422", response4->headers().getStatusValue());
  EXPECT_THAT(response4->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response4->body());

  cleanupUpstreamAndDownstream();
}

// Verify retry behavior for local replies from upstream filters. When retries are exhausted, the
// client receives the modified reply without host response stats. When a retry attempt succeeds,
// the client receives 200 OK.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, UpstreamFilterLocalReplyRetryAndExhaustion) {
  addRouteRetryPolicy(config_helper_, "5xx", 2);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Case 1: Retries exhausted — client receives the modified local reply; retries are charged,
  // while upstream host response stats and x-envoy-upstream-service-time remain unset.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("503", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response1->body());
  EXPECT_EQ(3, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(2));
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry_limit_exceeded",
                               testing::Eq(1));
  EXPECT_EQ(0UL, counterValueOrZero("cluster.cluster_0.upstream_rq_5xx"));
  EXPECT_EQ(0UL, counterValueOrZero("cluster.cluster_0.upstream_rq_503"));
  EXPECT_EQ(0UL, counterValueOrZero("cluster.cluster_0.upstream_rq_completed"));
  EXPECT_EQ(2UL, test_server_->counter("cluster.cluster_0.retry.upstream_rq_503")->value());
  EXPECT_TRUE(
      response1->headers().get(Http::LowerCaseString("x-envoy-upstream-service-time")).empty());

  // Case 2: Attempt 1 fails with 503 local reply in decodeHeaders; Attempt 2 succeeds with 200 OK.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(3));

  cleanupUpstreamAndDownstream();
}

// Upstream filter local replies did not come from the upstream host, so a 503 local reply is not
// reported to outlier detection and does not eject the host, even with consecutive_5xx: 1.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyNotReportedToOutlierDetection) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* outlier_detection =
        bootstrap.mutable_static_resources()->mutable_clusters(0)->mutable_outlier_detection();
    outlier_detection->mutable_consecutive_5xx()->set_value(1);
    outlier_detection->mutable_max_ejection_percent()->set_value(100);
  });
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  for (int i = 0; i < 2; ++i) {
    auto response =
        codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
    ASSERT_TRUE(response->waitForEndStream());
    ASSERT_TRUE(response->complete());
    EXPECT_EQ("503", response->headers().getStatusValue());
  }
  // Send a normal request that reaches the backend so outlier detection processes a real upstream
  // completion before asserting that no consecutive-5xx ejection occurred.
  auto normal_response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(normal_response->waitForEndStream());
  ASSERT_TRUE(normal_response->complete());
  EXPECT_EQ("200", normal_response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_200", testing::Eq(1));
  const std::string outlier_prefix = "cluster.cluster_0.outlier_detection.";
  EXPECT_EQ(0UL, counterValueOrZero(outlier_prefix + "ejections_detected_consecutive_5xx"));
  EXPECT_EQ(0UL, counterValueOrZero(outlier_prefix + "ejections_enforced_total"));
  EXPECT_EQ(0UL, counterValueOrZero("cluster.cluster_0.upstream_rq_503"));

  cleanupUpstreamAndDownstream();
}

// Verify that the router does not follow a 302 local reply as an internal redirect.
// The router forwards the local reply from the upstream filter directly to the client.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyIsNotInternallyRedirected) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        route->mutable_route()->mutable_internal_redirect_policy()->add_redirect_response_codes(
            302);
      });
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers = localReplyHeaders("GET", "encode-headers", "302");
  headers.addCopy("x-local-reply-location", "http://host/redirected");
  auto response = codec_client_->makeHeaderOnlyRequest(headers);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("302", response->headers().getStatusValue());
  EXPECT_EQ("http://host/redirected", response->headers().getLocationValue());
  EXPECT_EQ(1, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  EXPECT_EQ(0UL,
            counterValueOrZero("cluster.cluster_0.upstream_internal_redirect_succeeded_total"));
  EXPECT_EQ(0UL, counterValueOrZero("cluster.cluster_0.upstream_internal_redirect_failed_total"));

  cleanupUpstreamAndDownstream();
}

// Upstream filter chain: chain-filter-a -> chain-filter-b -> chain-filter-c -> codec, plus a
// downstream encoder filter:
// 1. Normal request decodes in order (a, b, c) and encodes in reverse order (c, b, a).
// 2. Local reply from chain-filter-b in decodeHeaders skips c's decode, runs decodeComplete()
//    before encoding, and traverses all upstream encoders (c, b, a) plus downstream encoder.
// 3. Direct local reply from chain-filter-b in encodeHeaders skips remaining upstream encoder (a)
//    while still running the downstream encoder filter.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, MultiFilterChainLocalReplyOrdering) {
  UpstreamConfigurableLocalReplyFilter::resetState();
  prependDownstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter("chain-filter-a");
  addUpstreamConfigurableLocalReplyFilter("chain-filter-b");
  addUpstreamConfigurableLocalReplyFilter("chain-filter-c");
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request 1: no local reply.
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("200", response1->headers().getStatusValue());
  EXPECT_EQ(1, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  auto upstream_headers =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  ASSERT_NE(nullptr, upstream_headers);
  EXPECT_THAT(*upstream_headers, ContainsHeader("x-upstream-decode-order",
                                                "chain-filter-a,chain-filter-b,chain-filter-c"));
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encode-order",
                                                   "chain-filter-c,chain-filter-b,chain-filter-a"));
  EXPECT_THAT(response1->headers(), ContainsHeader("x-downstream-encoder-modified", "yes"));

  // Request 2: chain-filter-b sends a local reply from decodeHeaders.
  UpstreamConfigurableLocalReplyFilter::resetState();
  Http::TestRequestHeaderMapImpl headers2 = localReplyHeaders("GET", "decode-headers", "503");
  headers2.addCopy("x-local-reply-target-filter", "chain-filter-b");
  auto response2 = codec_client_->makeHeaderOnlyRequest(headers2);
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("503", response2->headers().getStatusValue());
  EXPECT_EQ(1, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encode-order",
                                                   "chain-filter-c,chain-filter-b,chain-filter-a"));
  EXPECT_THAT(response2->headers(), ContainsHeader("x-downstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [downstream-encoded]", response2->body());
  EXPECT_THAT(FilterCallTracker::trace(),
              ElementsAre("chain-filter-a:decodeHeaders", "chain-filter-a:decodeComplete",
                          "chain-filter-b:decodeHeaders", "chain-filter-b:decodeComplete",
                          "chain-filter-c:encodeHeaders", "chain-filter-b:encodeHeaders",
                          "chain-filter-a:encodeHeaders", "downstream:encodeHeaders",
                          "chain-filter-c:encodeData", "chain-filter-b:encodeData",
                          "chain-filter-a:encodeData", "downstream:encodeData"));

  // Request 3: chain-filter-b sends a local reply from encodeHeaders (skipping chain-filter-a).
  UpstreamConfigurableLocalReplyFilter::resetState();
  Http::TestRequestHeaderMapImpl headers3 = localReplyHeaders("GET", "encode-headers", "503");
  headers3.addCopy("x-local-reply-target-filter", "chain-filter-b");
  auto response3 = codec_client_->makeHeaderOnlyRequest(headers3);
  ASSERT_TRUE(response3->waitForEndStream());
  ASSERT_TRUE(response3->complete());
  EXPECT_EQ("503", response3->headers().getStatusValue());
  EXPECT_TRUE(response3->headers().get(Http::LowerCaseString("x-upstream-encode-order")).empty());
  EXPECT_THAT(response3->headers(), ContainsHeader("x-downstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [downstream-encoded]", response3->body());
  EXPECT_THAT(FilterCallTracker::trace(),
              ElementsAre("chain-filter-a:decodeHeaders", "chain-filter-a:decodeComplete",
                          "chain-filter-b:decodeHeaders", "chain-filter-b:decodeComplete",
                          "chain-filter-c:decodeHeaders", "chain-filter-c:decodeComplete",
                          "chain-filter-c:encodeHeaders", "chain-filter-b:encodeHeaders",
                          "downstream:encodeHeaders", "downstream:encodeData"));

  cleanupUpstreamAndDownstream();
}

// Verify that local replies sent asynchronously from a posted dispatcher callback (after
// StopIteration / StopIterationAndBuffer) traverse earlier upstream encoder filters, and are
// retried (including replaying buffered request body) when matching the route retry policy.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       AsyncUpstreamDecoderFilterLocalReplyModifiedAndRetried) {
  autonomous_allow_incomplete_streams_ = true;
  addRouteRetryPolicy(config_helper_, "5xx", 1);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // 1. Non-retriable async local reply after decodeHeaders returned StopIteration.
  UpstreamConfigurableLocalReplyFilter::resetState();
  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "async-decode-headers", "403"));
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("403", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response1->body());

  // 2. Non-retriable async local reply after decodeData returned StopIterationAndBuffer.
  UpstreamConfigurableLocalReplyFilter::resetState();
  auto response2 = codec_client_->makeRequestWithBody(
      localReplyHeaders("POST", "async-decode-data", "413"), "request body");
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("413", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response2->body());

  // 3. Retriable async local reply after decodeHeaders succeeds on attempt 2.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  auto response3 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "async-decode-headers", "503"));
  ASSERT_TRUE(response3->waitForEndStream());
  ASSERT_TRUE(response3->complete());
  EXPECT_EQ("200", response3->headers().getStatusValue());
  EXPECT_THAT(response3->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

  // 4. Retriable async local reply after decodeData replays the buffered body and succeeds.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  Http::TestRequestHeaderMapImpl async_data_headers =
      localReplyHeaders("POST", "async-decode-data", "503");
  async_data_headers.addCopy(AutonomousStream::EXPECT_REQUEST_SIZE_BYTES,
                             std::to_string(absl::string_view("request body").size()));
  auto response4 = codec_client_->makeRequestWithBody(async_data_headers, "request body");
  ASSERT_TRUE(response4->waitForEndStream());
  ASSERT_TRUE(response4->complete());
  EXPECT_EQ("200", response4->headers().getStatusValue());
  EXPECT_THAT(response4->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(2));

  cleanupUpstreamAndDownstream();
}

// Verify that an earlier upstream encoder filter can pause a local reply (with body or header-only
// HEAD), modify it from a posted callback, and resume it via continueEncoding(), and that a resumed
// local reply matching the retry policy is retried by Router::Filter.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamEncoderFilterPausesResumesAndRetriesLocalReply) {
  addRouteRetryPolicy(config_helper_, "5xx", 1);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // 1. Non-retriable local reply with body: resumed after buffering body.
  UpstreamConfigurableLocalReplyFilter::resetState();
  UpstreamResponseModifyingEncoderFilter::async_pause_attempts_ = 1;
  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "400"));
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("400", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("x-async-encoder-resumed", "yes"));
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  const std::string expected_body = "upstream local reply [upstream-encoded]";
  EXPECT_EQ(expected_body, response1->body());
  EXPECT_EQ(std::to_string(expected_body.size()), response1->headers().getContentLengthValue());

  // 2. Header-only local reply (HEAD request): resumed directly from encodeHeaders.
  UpstreamConfigurableLocalReplyFilter::resetState();
  UpstreamResponseModifyingEncoderFilter::async_pause_attempts_ = 1;
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("HEAD", "decode-headers-head", "400"));
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("400", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-async-encoder-resumed", "yes"));
  EXPECT_TRUE(response2->body().empty());

  // 3. Retriable 503 local reply paused and resumed on attempt 1; attempt 2 succeeds without pause.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  UpstreamResponseModifyingEncoderFilter::async_pause_attempts_ = 1;
  auto response3 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response3->waitForEndStream());
  ASSERT_TRUE(response3->complete());
  EXPECT_EQ("200", response3->headers().getStatusValue());
  EXPECT_THAT(response3->headers(), Not(ContainsHeader("x-async-encoder-resumed", "yes")));
  EXPECT_THAT(response3->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  EXPECT_EQ(2, UpstreamResponseModifyingEncoderFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

  cleanupUpstreamAndDownstream();
}

// Verify that an upstream filter local reply sent while decoding the request body resets the
// in-flight upstream stream, and that the retry replays headers, body and trailers.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyInDecodeDataResetsUpstreamAndRetryReplaysRequest) {
  testLocalReplyResetsUpstreamAndRetryReplaysRequest("decode-data");
}

// Same as above, with the local reply sent while decoding the request trailers.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyInDecodeTrailersResetsUpstreamAndRetryReplaysRequest) {
  testLocalReplyResetsUpstreamAndRetryReplaysRequest("decode-trailers");
}

// Verify that an upstream encoder filter rewriting the :status of a local reply changes whether
// Router::Filter retries it.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamEncoderFilterStatusRewriteChangesLocalReplyRetriability) {
  addRouteRetryPolicy(config_helper_, "5xx", 2);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Case A: a 400 local reply rewritten to 503 is retried, and attempt 2 succeeds.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  UpstreamResponseModifyingEncoderFilter::rewrite_status_code_ = 503;
  UpstreamResponseModifyingEncoderFilter::max_action_attempts_ = 1;
  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "400"));
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("200", response1->headers().getStatusValue());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

  // Case B: a 503 local reply rewritten to 400 is not retried.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  UpstreamResponseModifyingEncoderFilter::rewrite_status_code_ = 400;
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("400", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response2->body());
  EXPECT_EQ(1, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  EXPECT_EQ(1UL, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());

  cleanupUpstreamAndDownstream();
}

// Verify upstream encoder filter local replies on a real backend response:
// 1. When non-retriable (422 under retry_on: 5xx), resets the backend stream and sends a direct
//    local reply that skips earlier upstream encoder filters.
// 2. When retriable (503 under retry_on: 5xx), resets the backend stream and retries on a new
//    backend stream.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamEncoderFilterLocalReplyOnBackendResponse) {
  autonomous_upstream_ = false;
  addRouteRetryPolicy(config_helper_, "5xx", 2);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Case 1: Non-retriable 422 local reply in encodeHeaders resets backend and skips earlier
  // upstream encoder filter.
  UpstreamConfigurableLocalReplyFilter::resetState();
  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "encode-headers", "422"));
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  upstream_request_->encodeData(5, false);
  ASSERT_TRUE(upstream_request_->waitForReset());

  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("422", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), Not(ContainsHeader("x-upstream-encoder-modified", "yes")));
  EXPECT_EQ("upstream local reply", response1->body());
  EXPECT_EQ(0UL, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());

  // Case 2: Retriable 503 local reply in encodeHeaders resets attempt 1 and succeeds on attempt 2.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "encode-headers", "503"));
  waitForNextUpstreamRequest();
  FakeStreamPtr first_attempt = std::move(upstream_request_);
  first_attempt->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  first_attempt->encodeData(5, false);
  ASSERT_TRUE(first_attempt->waitForReset());

  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  upstream_request_->encodeData(10, true);

  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ(10U + UpstreamResponseModifyingEncoderFilter::BodySuffix.size(),
            response2->body().size());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

  cleanupUpstreamAndDownstream();
}

// Verify that when an earlier upstream encoder filter sends its own 503 local reply while encoding
// a 400 decoder local reply, Router::Filter receives the 503 override and retries it under 5xx.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       ChainedUpstreamEncoderLocalReplyOverridesAndRetries) {
  addRouteRetryPolicy(config_helper_, "5xx", 1);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Case 1: Chained 503 override on every attempt exhausts retry and returns the encoder override.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  UpstreamResponseModifyingEncoderFilter::chained_local_reply_code_ = 503;
  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "400"));
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("503", response1->headers().getStatusValue());
  EXPECT_EQ("encoder override reply", response1->body());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

  // Case 2: Chained 503 override on attempt 1 triggers retry, and attempt 2 succeeds with 200 OK.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  UpstreamResponseModifyingEncoderFilter::chained_local_reply_code_ = 503;
  UpstreamResponseModifyingEncoderFilter::max_action_attempts_ = 1;
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "400"));
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(2));

  cleanupUpstreamAndDownstream();
}

// Verify that an upstream encoder filter local reply sent from encodeData, after the backend's
// response headers were already forwarded downstream, resets both streams cleanly.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamEncoderFilterLocalReplyInEncodeDataAfterHeadersResetsStream) {
  autonomous_upstream_ = false;
  useAccessLog("%RESPONSE_CODE_DETAILS%|%RESPONSE_FLAGS%");
  UpstreamConfigurableLocalReplyFilter::resetState();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "encode-data", "500"));

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());

  upstream_request_->encodeData(10, false);
  ASSERT_TRUE(upstream_request_->waitForReset());
  ASSERT_TRUE(response->waitForReset());
  EXPECT_FALSE(response->complete());
  EXPECT_TRUE(response->body().empty());
  // The local reply never reaches the router, but the downstream stream info records its details
  // without extra response flags.
  EXPECT_THAT(waitForAccessLog(access_log_name_), HasSubstr("upstream_encode_data_local_reply|-"));

  cleanupUpstreamAndDownstream();
}

// Verify gRPC upstream filter local replies: a header-only gRPC response that traverses the
// upstream encoder filters and is retried under retry_on: unavailable.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, UpstreamFilterGrpcLocalReplyAndRetry) {
  addRouteRetryPolicy(config_helper_, "unavailable", 2);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl grpc_headers =
      localReplyHeaders("POST", "decode-headers-grpc", "503");
  grpc_headers.addCopy("content-type", "application/grpc");
  grpc_headers.addCopy("te", "trailers");

  // Case 1: every attempt fails; the client receives the header-only gRPC local reply.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  auto response1 = codec_client_->makeHeaderOnlyRequest(grpc_headers);
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("200", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("content-type", "application/grpc"));
  EXPECT_THAT(response1->headers(), ContainsHeader("grpc-status", "14"));
  EXPECT_THAT(response1->headers(), ContainsHeader("grpc-message", "upstream grpc reject"));
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_TRUE(response1->body().empty());
  EXPECT_EQ(nullptr, response1->trailers());
  EXPECT_EQ(3, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(2));
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry_limit_exceeded",
                               testing::Eq(1));

  // Case 2: attempt 1 fails with the gRPC local reply and attempt 2 succeeds.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  auto response2 = codec_client_->makeHeaderOnlyRequest(grpc_headers);
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  EXPECT_EQ(nullptr, response2->headers().GrpcStatus());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(3));

  cleanupUpstreamAndDownstream();
}

// Verify HEAD request upstream filter local replies: header-only responses that preserve the
// local reply content-length and are retried under retry_on: 5xx.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, UpstreamFilterHeadLocalReplyAndRetry) {
  // The backend is driven explicitly so that it can answer the HEAD retry with a header-only
  // response.
  autonomous_upstream_ = false;
  addRouteRetryPolicy(config_helper_, "5xx", 2);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  const Http::TestRequestHeaderMapImpl head_headers =
      localReplyHeaders("HEAD", "decode-headers-head", "503");

  // Case 1: every attempt fails; the client receives the header-only local reply.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  auto response1 = codec_client_->makeHeaderOnlyRequest(head_headers);
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("503", response1->headers().getStatusValue());
  EXPECT_EQ(std::to_string(absl::string_view("head error body").size()),
            response1->headers().getContentLengthValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_TRUE(response1->body().empty());
  EXPECT_EQ(3, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(2));

  // Case 2: attempt 1 fails and attempt 2 is served by the backend.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  auto response2 = codec_client_->makeHeaderOnlyRequest(head_headers);
  waitForNextUpstreamRequest();
  EXPECT_EQ("HEAD", upstream_request_->headers().getMethodValue());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());
  EXPECT_TRUE(response2->body().empty());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(3));

  cleanupUpstreamAndDownstream();
}

// Verify %RESPONSE_CODE_DETAILS%, %UPSTREAM_HOST%, %UPSTREAM_REQUEST_ATTEMPT_COUNT% and
// %RESPONSE_FLAGS% in the downstream access log for upstream filter local replies, and that a
// successful retry does not keep stale details from attempt 1.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyAccessLogDetailsAndUpstreamHost) {
  useAccessLog("%RESPONSE_CODE_DETAILS%|%UPSTREAM_HOST%|%UPSTREAM_REQUEST_ATTEMPT_COUNT%|"
               "%RESPONSE_FLAGS%");
  addRouteRetryPolicy(config_helper_, "5xx", 1);
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  const std::string upstream_host = fake_upstreams_[0]->localAddress()->asString();

  // Entry 0: local reply from onHostSelected (403 is not retriable under 5xx).
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1,
                                                   /*on_host_selected_code=*/403);
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("403", response1->headers().getStatusValue());
  const std::string log1 = waitForAccessLog(access_log_name_, 0);
  EXPECT_THAT(log1, HasSubstr(absl::StrCat("upstream_on_host_selected_local_reply|", upstream_host,
                                           "|1|-")));
  EXPECT_THAT(log1, Not(HasSubstr("via_upstream")));

  // Entry 1: local reply from decodeHeaders returned after exhausting retries.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("503", response2->headers().getStatusValue());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  const std::string log2 = waitForAccessLog(access_log_name_, 1);
  EXPECT_THAT(log2, HasSubstr(absl::StrCat("upstream_decode_headers_local_reply|", upstream_host,
                                           "|2|URX")));
  EXPECT_THAT(log2, Not(HasSubstr("via_upstream")));

  // Entry 2: attempt 1 fails with a local reply and attempt 2 is served by the backend.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  auto response3 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response3->waitForEndStream());
  EXPECT_EQ("200", response3->headers().getStatusValue());
  const std::string log3 = waitForAccessLog(access_log_name_, 2);
  EXPECT_THAT(log3, HasSubstr(absl::StrCat("via_upstream|", upstream_host, "|2|-")));
  EXPECT_THAT(log3, Not(HasSubstr("local_reply")));

  cleanupUpstreamAndDownstream();
}

// Verify that an upstream filter local reply flows through Router::Filter (which applies route
// response_headers_to_add) and downstream encoder filters without invoking the downstream HCM
// LocalReply::rewrite() mapper or downstream filter onLocalReply(), whereas a downstream local
// reply invokes both.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyAppliesRouteResponseHeadersAndSkipsHcmLocalReplyRewrite) {
  prependDownstreamResponseModifyingFilter();
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_local_reply_config()
            ->mutable_body_format()
            ->mutable_text_format_source()
            ->set_inline_string("hcm-rewritten-local-reply");
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        route->mutable_match()->set_prefix("/routed");
        auto* header_to_add = route->add_response_headers_to_add();
        header_to_add->mutable_header()->set_key("x-route-response-header");
        header_to_add->mutable_header()->set_value("from-route");
      });
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // 1. Upstream filter local reply on a matched route: route response_headers_to_add is applied by
  // Router::Filter, and neither HCM local_reply_config nor downstream onLocalReply() runs.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  Http::TestRequestHeaderMapImpl upstream_reply_headers =
      localReplyHeaders("GET", "decode-headers", "503");
  upstream_reply_headers.setPath("/routed");
  auto response1 = codec_client_->makeHeaderOnlyRequest(upstream_reply_headers);
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("503", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("x-route-response-header", "from-route"));
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_THAT(response1->headers(), ContainsHeader("x-downstream-encoder-modified", "yes"));
  EXPECT_THAT(response1->headers(), Not(ContainsHeader("x-downstream-saw-on-local-reply", "yes")));
  EXPECT_EQ("upstream local reply [upstream-encoded] [downstream-encoded]", response1->body());

  // 2. Downstream route-not-found local reply: invokes downstream onLocalReply() and HCM
  // local_reply_config rewrite.
  Http::TestRequestHeaderMapImpl unmatched_headers{
      {":method", "GET"}, {":path", "/unmatched"}, {":scheme", "https"}, {":authority", "host"}};
  auto response2 = codec_client_->makeHeaderOnlyRequest(unmatched_headers);
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("404", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-downstream-saw-on-local-reply", "yes"));
  EXPECT_EQ("hcm-rewritten-local-reply [downstream-encoded]", response2->body());

  cleanupUpstreamAndDownstream();
}

// When envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain is disabled,
// an upstream filter local reply delegates directly to the downstream filter manager: it bypasses
// upstream encoder filters and Router::Filter retries, and runs downstream onLocalReply() and HCM
// local_reply_config rewrite.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       UpstreamFilterLocalReplyWithRuntimeFlagDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain", "false");
  addRouteRetryPolicy(config_helper_, "5xx", 2);
  prependDownstreamResponseModifyingFilter();
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_local_reply_config()
            ->mutable_body_format()
            ->mutable_text_format_source()
            ->set_inline_string("hcm-rewritten-local-reply");
      });
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_THAT(response->headers(), Not(ContainsHeader("x-upstream-encoder-modified", "yes")));
  EXPECT_THAT(response->headers(), ContainsHeader("x-downstream-saw-on-local-reply", "yes"));
  EXPECT_EQ("hcm-rewritten-local-reply [downstream-encoded]", response->body());
  EXPECT_EQ(1, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  EXPECT_EQ(1, UpstreamResponseModifyingEncoderFilter::total_attempts_.load());
  EXPECT_EQ(0UL, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());

  cleanupUpstreamAndDownstream();
}

// Verify that when an upstream filter sends a local reply in onHostSelected(), the selected host
// is recorded on the UpstreamRequest so a retry host predicate excludes that host on retry and
// routes the retry attempt to a different host in a 2-endpoint cluster.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       OnHostSelectedLocalReplyRetriedOnDifferentHostWithPreviousHostsPredicate) {
  setUpstreamCount(2);
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
    auto* locality_lb = cluster->mutable_load_assignment()->mutable_endpoints(0);
    ASSERT_EQ(1, locality_lb->lb_endpoints_size());
    *locality_lb->add_lb_endpoints() = locality_lb->lb_endpoints(0);
    // Weight endpoint 0 heavily (10 vs 1) so weighted round-robin would keep picking endpoint 0
    // on retry unless the retry host predicate excludes the host attempted in onHostSelected().
    locality_lb->mutable_lb_endpoints(0)->mutable_load_balancing_weight()->set_value(10);
    locality_lb->mutable_lb_endpoints(1)->mutable_load_balancing_weight()->set_value(1);
  });
  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    auto* route =
        hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0)->mutable_route();
    auto* retry_policy = route->mutable_retry_policy();
    retry_policy->set_retry_on("5xx");
    retry_policy->mutable_num_retries()->set_value(1);
    retry_policy->set_host_selection_retry_max_attempts(10);
    auto* predicate = retry_policy->add_retry_host_predicate();
    predicate->set_name("envoy.test.exclude_attempted_hosts_predicate");
    std::ignore =
        predicate->mutable_typed_config()->PackFrom(::test::integration::TestHostPredicate());
  });
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1,
                                                   /*on_host_selected_code=*/503);
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

  const std::vector<std::string> selected_hosts = FilterCallTracker::selectedHosts();
  ASSERT_EQ(2U, selected_hosts.size());
  EXPECT_NE(selected_hosts[0], selected_hosts[1]);

  auto upstream0_headers =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  auto upstream1_headers =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[1].get())->lastRequestHeaders();
  const std::string upstream0_addr = fake_upstreams_[0]->localAddress()->asString();
  const std::string upstream1_addr = fake_upstreams_[1]->localAddress()->asString();
  if (selected_hosts[0] == upstream0_addr) {
    EXPECT_EQ(upstream1_addr, selected_hosts[1]);
    EXPECT_EQ(nullptr, upstream0_headers);
    EXPECT_NE(nullptr, upstream1_headers);
  } else {
    EXPECT_EQ(upstream1_addr, selected_hosts[0]);
    EXPECT_EQ(upstream0_addr, selected_hosts[1]);
    EXPECT_EQ(nullptr, upstream1_headers);
    EXPECT_NE(nullptr, upstream0_headers);
  }

  cleanupUpstreamAndDownstream();
}

// Verify end-to-end HTTP/1.1 downstream + HTTP/1.1 upstream filter local reply and retry over a
// persistent connection.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       Http11DownstreamAndUpstreamFilterLocalReplyAndRetry) {
  setDownstreamProtocol(Http::CodecType::HTTP1);
  setUpstreamProtocol(Http::CodecType::HTTP1);
  addRouteRetryPolicy(config_helper_, "5xx", 1);
  addUpstreamResponseModifyingFilter();
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request 1: attempt 1 fails with a 503 local reply in decodeHeaders; retry succeeds over
  // HTTP/1.1.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/1);
  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("200", response1->headers().getStatusValue());
  EXPECT_THAT(response1->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(1));

  // Request 2 on the same HTTP/1.1 keep-alive connection: retries exhausted, local reply returned.
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  auto response2 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "503"));
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("503", response2->headers().getStatusValue());
  EXPECT_THAT(response2->headers(), ContainsHeader("x-upstream-encoder-modified", "yes"));
  EXPECT_EQ("upstream local reply [upstream-encoded]", response2->body());
  EXPECT_EQ(2, UpstreamConfigurableLocalReplyFilter::total_attempts_.load());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_retry", testing::Eq(2));

  cleanupUpstreamAndDownstream();
}

// Verify that an HTTP/1.1 400 local reply from an upstream filter skips downstream
// onLocalReply() and keeps the downstream connection open.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       Http11BadRequestLocalReplyKeepsDownstreamConnectionOpen) {
  setDownstreamProtocol(Http::CodecType::HTTP1);
  setUpstreamProtocol(Http::CodecType::HTTP1);
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response1 =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "400"));
  ASSERT_TRUE(response1->waitForEndStream());
  ASSERT_TRUE(response1->complete());
  EXPECT_EQ("400", response1->headers().getStatusValue());
  EXPECT_EQ(nullptr, response1->headers().Connection());

  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// Verify that disabling the runtime guard restores downstream onLocalReply() for an HTTP/1.1
// 400 local reply and closes the downstream connection.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       Http11BadRequestLocalReplyClosesDownstreamConnectionWhenRuntimeFlagDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain", "false");
  setDownstreamProtocol(Http::CodecType::HTTP1);
  setUpstreamProtocol(Http::CodecType::HTTP1);
  UpstreamConfigurableLocalReplyFilter::resetState(/*fail_attempts=*/-1);
  addUpstreamConfigurableLocalReplyFilter();
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response =
      codec_client_->makeHeaderOnlyRequest(localReplyHeaders("GET", "decode-headers", "400"));
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("400", response->headers().getStatusValue());
  EXPECT_EQ("close", response->headers().getConnectionValue());
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

INSTANTIATE_TEST_SUITE_P(
    IpVersions, StaticRouterOrClusterFiltersIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()));

class StaticRouterAndClusterFiltersIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public UpstreamHttpFilterIntegrationTestBase {
public:
  StaticRouterAndClusterFiltersIntegrationTest()
      : UpstreamHttpFilterIntegrationTestBase(GetParam(), false) {}

  void routeRetryAndFilterReturnStopIteration(bool send_body) {
    autonomous_upstream_ = false;
    config_helper_.prependFilter(R"EOF(
name: encode-headers-return-stop-iteration-filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.EncodeHeadersReturnStopIterationFilterConfig
)EOF",
                                 false);

    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* route = hcm.mutable_route_config()
                            ->mutable_virtual_hosts(0)
                            ->mutable_routes(0)
                            ->mutable_route();
          route->mutable_timeout()->set_seconds(60);
          auto* retry_policy = route->mutable_retry_policy();
          retry_policy->set_retry_on("5xx,connect-failure,refused-stream");
          retry_policy->mutable_num_retries()->set_value(5);
          retry_policy->mutable_per_try_timeout()->set_seconds(30);
          retry_policy->mutable_retry_back_off()->mutable_base_interval()->set_seconds(1);
        });
    initialize();

    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto response = codec_client_->makeRequestWithBody(default_request_headers_, 10);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
    if (send_body) {
      upstream_request_->encodeData(100, true);
    } else {
      upstream_request_->encodeTrailers(
          Http::TestResponseTrailerMapImpl{{"x-test-trailers", "Yes"}});
    }
    EXPECT_TRUE(upstream_request_->complete());

    // Router filter send retries.
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
    upstream_request_->encodeData(100, true);
    EXPECT_TRUE(upstream_request_->complete());
    ASSERT_TRUE(response->waitForEndStream());
    ASSERT_TRUE(response->complete());
  }
};

// Only cluster-specified filters should be applied.
TEST_P(StaticRouterAndClusterFiltersIntegrationTest, StaticRouterAndClusterFilters) {
  addStaticClusterFilter(
      getAddHeaderFilterConfig("foo", default_header_key_, "value-from-cluster"));
  addStaticRouterFilter(getAddHeaderFilterConfig("bar", default_header_key_, "value-from-router"));
  addCodecClusterFilter();
  addCodecRouterFilter();
  initialize();

  auto headers = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers, default_header_key_, "value-from-cluster");
}

// Test route retries on 5xx and an upstream filter returns StopIteration.
TEST_P(StaticRouterAndClusterFiltersIntegrationTest, RouterRetrySendBody) {
  routeRetryAndFilterReturnStopIteration(/*send_body*/ true);
}

TEST_P(StaticRouterAndClusterFiltersIntegrationTest, RouterRetrySendTrailers) {
  routeRetryAndFilterReturnStopIteration(/*send_body*/ false);
}

INSTANTIATE_TEST_SUITE_P(IpVersions, StaticRouterAndClusterFiltersIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()));

class GrpcClientIntegrationParamTestWithVariantUpstreamConfig
    : public testing::TestWithParam<
          std::tuple<std::tuple<Network::Address::IpVersion, Grpc::ClientType>, bool>> {
public:
  static std::string protocolTestParamsToString(
      const ::testing::TestParamInfo<
          std::tuple<std::tuple<Network::Address::IpVersion, Grpc::ClientType>, bool>>& p) {
    return fmt::format(
        "{}_{}_{}", TestUtility::ipVersionToString(std::get<0>(std::get<0>(p.param))),
        std::get<1>(std::get<0>(p.param)) == Grpc::ClientType::GoogleGrpc ? "GoogleGrpc"
                                                                          : "EnvoyGrpc",
        std::get<1>(p.param) ? "WithRouterFilters" : "WithClusterFilters");
  }
};

class UpstreamHttpExtensionDiscoveryIntegrationTestBase
    : public Grpc::BaseGrpcClientIntegrationParamTest,
      public UpstreamHttpFilterIntegrationTestBase {
public:
  UpstreamHttpExtensionDiscoveryIntegrationTestBase(Network::Address::IpVersion version,
                                                    bool use_router_filters)
      : UpstreamHttpFilterIntegrationTestBase(version, use_router_filters) {}

  void setDynamicFilterConfig(HttpFilterProto* filter, const std::string& name,
                              bool apply_without_warming, bool set_default_config = true,
                              bool rate_limit = false, bool second_connection = false) {
    filter->set_name(name);

    auto* discovery = filter->mutable_config_discovery();
    discovery->add_type_urls("type.googleapis.com/test.integration.filters.AddHeaderFilterConfig");
    if (set_default_config) {
      auto default_configuration = test::integration::filters::AddHeaderFilterConfig();
      default_configuration.set_header_key(default_header_key_);
      default_configuration.set_header_value(default_header_value_);
      std::ignore = discovery->mutable_default_config()->PackFrom(default_configuration);
    }

    discovery->set_apply_default_config_without_warming(apply_without_warming);
    discovery->mutable_config_source()->set_resource_api_version(
        envoy::config::core::v3::ApiVersion::V3);
    auto* api_config_source = discovery->mutable_config_source()->mutable_api_config_source();
    api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
    api_config_source->set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
    if (rate_limit) {
      api_config_source->mutable_rate_limit_settings()->mutable_max_tokens()->set_value(10);
    }
    auto* grpc_service = api_config_source->add_grpc_services();
    if (!second_connection) {
      setGrpcService(*grpc_service, std::string(EcdsClusterName),
                     getEcdsFakeUpstream().localAddress());
    } else {
      setGrpcService(*grpc_service, std::string(Ecds2ClusterName),
                     getEcds2FakeUpstream().localAddress());
    }
  }

  void addDynamicClusterFilter(const std::string& name, bool apply_without_warming,
                               bool set_default_config = true, bool rate_limit = false,
                               bool second_connection = false) {
    config_helper_.addConfigModifier([name, apply_without_warming, set_default_config, rate_limit,
                                      second_connection,
                                      this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      ConfigHelper::HttpProtocolOptions protocol_options =
          MessageUtil::anyConvert<ConfigHelper::HttpProtocolOptions>(
              (*cluster->mutable_typed_extension_protocol_options())
                  ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]);
      auto* filter = protocol_options.add_http_filters();
      setDynamicFilterConfig(filter, name, apply_without_warming, set_default_config, rate_limit,
                             second_connection);
      std::ignore = (*cluster->mutable_typed_extension_protocol_options())
                        ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                            .PackFrom(protocol_options);
    });
  }

  void addDynamicRouterFilter(const std::string& name, bool apply_without_warming,
                              bool set_default_config = true, bool rate_limit = false,
                              bool second_connection = false) {
    config_helper_.addConfigModifier(
        [name, apply_without_warming, set_default_config, rate_limit, second_connection, this](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) -> void {
          HttpFilterProto& router_filter = *hcm.mutable_http_filters(0);
          ASSERT_EQ(router_filter.name(), "envoy.filters.http.router");
          envoy::extensions::filters::http::router::v3::Router router;
          std::ignore = router_filter.typed_config().UnpackTo(&router);
          auto* filter = router.add_upstream_http_filters();
          setDynamicFilterConfig(filter, name, apply_without_warming, set_default_config,
                                 rate_limit, second_connection);
          std::ignore = router_filter.mutable_typed_config()->PackFrom(router);
        });
  }

  void addDynamicFilter(const std::string& name, bool apply_without_warming,
                        bool set_default_config = true, bool rate_limit = false,
                        bool second_connection = false) {
    if (useRouterFilters()) {
      addDynamicRouterFilter(name, apply_without_warming, set_default_config, rate_limit,
                             second_connection);
    } else {
      addDynamicClusterFilter(name, apply_without_warming, set_default_config, rate_limit,
                              second_connection);
    }
  }

  void addEcdsCluster(const std::string& cluster_name) {
    // Add an xDS cluster for extension config discovery.
    config_helper_.addConfigModifier(
        [cluster_name](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* ecds_cluster = bootstrap.mutable_static_resources()->add_clusters();
          ecds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
          ecds_cluster->set_name(cluster_name);
          ecds_cluster->mutable_typed_extension_protocol_options()->clear();
          ConfigHelper::setHttp2(*ecds_cluster);
        });
  }

  void initialize() override {
    defer_listener_finalization_ = true;
    setUpstreamCount(1);
    addEcdsCluster(std::string(EcdsClusterName));
    // Use gRPC LDS instead of default file LDS.
    use_lds_ = false;
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* lds_cluster = bootstrap.mutable_static_resources()->add_clusters();
      lds_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      lds_cluster->set_name("lds_cluster");
      lds_cluster->mutable_typed_extension_protocol_options()->clear();
      ConfigHelper::setHttp2(*lds_cluster);
    });

    // In case to configure both HTTP and Listener ECDS filters, adding the 2nd ECDS cluster.
    if (two_ecds_filters_) {
      addEcdsCluster(std::string(Ecds2ClusterName));
    }

    // Must be the last since it nukes static listeners.
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      listener_config_.Swap(bootstrap.mutable_static_resources()->mutable_listeners(0));
      listener_config_.set_name(listener_name_);
      ENVOY_LOG_MISC(debug, "listener config: {}", listener_config_.DebugString());
      bootstrap.mutable_static_resources()->mutable_listeners()->Clear();
      auto* lds_config_source = bootstrap.mutable_dynamic_resources()->mutable_lds_config();
      lds_config_source->set_resource_api_version(envoy::config::core::v3::ApiVersion::V3);
      auto* lds_api_config_source = lds_config_source->mutable_api_config_source();
      lds_api_config_source->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);
      lds_api_config_source->set_transport_api_version(envoy::config::core::v3::V3);
      envoy::config::core::v3::GrpcService* grpc_service =
          lds_api_config_source->add_grpc_services();
      setGrpcService(*grpc_service, "lds_cluster", getLdsFakeUpstream().localAddress());
    });

    HttpIntegrationTest::initialize();
    test_server_->waitForCounter("listener_manager.lds.update_success", Ge(1));
    EXPECT_EQ(test_server_->server().initManager().state(), Init::Manager::State::Initialized);
    registerTestServerPorts({"http"});
  }

  void resetConnection(FakeHttpConnectionPtr& connection) {
    if (connection != nullptr) {
      AssertionResult result = connection->close();
      RELEASE_ASSERT(result, result.message());
      result = connection->waitForDisconnect();
      RELEASE_ASSERT(result, result.message());
      connection.reset();
    }
  }

  ~UpstreamHttpExtensionDiscoveryIntegrationTestBase() override {
    resetConnection(ecds_connection_);
    resetConnection(lds_connection_);
    resetConnection(ecds2_connection_);
  }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    // Create the extension config discovery upstream (fake_upstreams_[1]).
    addFakeUpstream(Http::CodecType::HTTP2);
    // Create the listener config discovery upstream (fake_upstreams_[2]).
    addFakeUpstream(Http::CodecType::HTTP2);
    if (two_ecds_filters_) {
      addFakeUpstream(Http::CodecType::HTTP2);
    }
  }

  // Wait for ECDS stream.
  void waitForEcdsStream(FakeUpstream& upstream, FakeHttpConnectionPtr& connection,
                         FakeStreamPtr& stream) {
    AssertionResult result = upstream.waitForHttpConnection(*dispatcher_, connection);
    ASSERT_TRUE(result);
    result = connection->waitForNewStream(*dispatcher_, stream);
    ASSERT_TRUE(result);
    stream->startGrpcStream();
  }

  void waitXdsStream() {
    // Wait for LDS stream.
    auto& lds_upstream = getLdsFakeUpstream();
    AssertionResult result = lds_upstream.waitForHttpConnection(*dispatcher_, lds_connection_);
    RELEASE_ASSERT(result, result.message());
    result = lds_connection_->waitForNewStream(*dispatcher_, lds_stream_);
    RELEASE_ASSERT(result, result.message());
    lds_stream_->startGrpcStream();

    // Response with initial LDS.
    sendLdsResponse("initial");

    waitForEcdsStream(getEcdsFakeUpstream(), ecds_connection_, ecds_stream_);
    if (two_ecds_filters_) {
      // Wait for 2nd ECDS stream.
      waitForEcdsStream(getEcds2FakeUpstream(), ecds2_connection_, ecds2_stream_);
    }
  }

  void sendLdsResponse(const std::string& version) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_type_url(Config::TestTypeUrl::get().Listener);
    std::ignore = response.add_resources()->PackFrom(listener_config_);
    lds_stream_->sendGrpcMessage(response);
  }

  void sendXdsResponse(const std::string& name, const std::string& version, const std::string& key,
                       const std::string& val, bool ttl = false, bool second_connection = false) {
    envoy::config::core::v3::TypedExtensionConfig typed_config;
    typed_config.set_name(name);

    auto configuration = test::integration::filters::AddHeaderFilterConfig();
    configuration.set_header_key(key);
    configuration.set_header_value(val);
    std::ignore = typed_config.mutable_typed_config()->PackFrom(configuration);

    envoy::service::discovery::v3::Resource resource;
    resource.set_name(name);
    std::ignore = resource.mutable_resource()->PackFrom(typed_config);
    if (ttl) {
      resource.mutable_ttl()->set_seconds(1);
    }

    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_type_url("type.googleapis.com/envoy.config.core.v3.TypedExtensionConfig");
    std::ignore = response.add_resources()->PackFrom(resource);

    if (!second_connection) {
      ecds_stream_->sendGrpcMessage(response);
    } else {
      ecds2_stream_->sendGrpcMessage(response);
    }
  }

  // Utilities used for config dump.
  absl::string_view request(const std::string port_key, const std::string method,
                            const std::string endpoint, BufferingStreamDecoderPtr& response) {
    response = IntegrationUtil::makeSingleRequest(lookupPort(port_key), method, endpoint, "",
                                                  Http::CodecType::HTTP1, version_);
    EXPECT_TRUE(response->complete());
    return response->headers().getStatusValue();
  }

  absl::string_view contentType(const BufferingStreamDecoderPtr& response) {
    const Http::HeaderEntry* entry = response->headers().ContentType();
    if (entry == nullptr) {
      return "(null)";
    }
    return entry->value().getStringView();
  }

  const std::string filter_name_ = "foo";
  bool two_ecds_filters_{false};
  FakeUpstream& getEcdsFakeUpstream() const { return *fake_upstreams_[1]; }
  FakeUpstream& getLdsFakeUpstream() const { return *fake_upstreams_[2]; }
  FakeUpstream& getEcds2FakeUpstream() const { return *fake_upstreams_[3]; }

  // gRPC LDS set-up
  envoy::config::listener::v3::Listener listener_config_;
  std::string listener_name_{"testing-listener-0"};
  FakeHttpConnectionPtr lds_connection_{nullptr};
  FakeStreamPtr lds_stream_{nullptr};

  // gRPC ECDS set-up
  FakeHttpConnectionPtr ecds_connection_{nullptr};
  FakeStreamPtr ecds_stream_{nullptr};
  FakeHttpConnectionPtr ecds2_connection_{nullptr};
  FakeStreamPtr ecds2_stream_{nullptr};
};

class DynamicRouterOrClusterFiltersIntegrationTest
    : public GrpcClientIntegrationParamTestWithVariantUpstreamConfig,
      public UpstreamHttpExtensionDiscoveryIntegrationTestBase {
public:
  DynamicRouterOrClusterFiltersIntegrationTest()
      : UpstreamHttpExtensionDiscoveryIntegrationTestBase(
            DynamicRouterOrClusterFiltersIntegrationTest::ipVersion(), std::get<1>(GetParam())) {}

  Network::Address::IpVersion ipVersion() const override {
    return std::get<0>(std::get<0>(GetParam()));
  }
  Grpc::ClientType clientType() const override { return std::get<1>(std::get<0>(GetParam())); }
};

// All upstream HTTP filters that are applied to cluster config must apply default config
// without warming. Otherwise, clusters initialization enters deadlock.
TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, BasicSuccess) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter(filter_name_, true);
  addCodecFilter();
  initialize();

  // Expect default headers before config is updated
  auto headers1 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers1, default_header_value_);

  // Send 1st config update.
  sendXdsResponse(filter_name_, "1", default_header_key_, "test-val1");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));
  auto headers2 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers2, "test-val1");

  // Send 2nd config update.
  sendXdsResponse(filter_name_, "1", default_header_key_, "test-val2");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(2));
  auto headers3 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers3, "test-val2");
};

TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, BasicSuccessWithTtl) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter(filter_name_, true);
  addCodecFilter();
  initialize();

  // Send 1st config update.
  sendXdsResponse(filter_name_, "1", default_header_key_, "test-val1", true);
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));
  auto headers1 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers1, "test-val1");

  // Wait for configuration expiry, the default configuration should be applied.
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(2));
  auto headers2 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers2, default_header_value_);
};

TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, BasicWithConfigFail) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter(filter_name_, true);
  addCodecFilter();
  initialize();

  // Send config update with invalid config (header value length has to >=2).
  sendXdsResponse(filter_name_, "1", default_header_key_, "x");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_fail", Eq(1));
  auto headers = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers, default_header_value_);
};

TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, TwoSubscriptionsSameName) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter(filter_name_, true);
  addDynamicFilter(filter_name_, true);
  addCodecFilter();
  initialize();

  sendXdsResponse(filter_name_, "1", default_header_key_, "test-val");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));
  auto headers = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers, "test-val,test-val");
}

TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, TwoSubscriptionsDifferentName) {
  two_ecds_filters_ = true;
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter("foo", true);
  addDynamicFilter("bar", true, true, false, true);
  addCodecFilter();
  initialize();

  auto headers1 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers1, default_header_value_ + "," + default_header_value_);

  // Send 1st config update.
  sendXdsResponse("foo", "1", "header-key1", "test-val1");
  sendXdsResponse("bar", "1", "header-key2", "test-val1", false, true);
  test_server_->waitForCounter("extension_config_discovery.upstream_http_filter.foo.config_reload",
                               Eq(1));
  test_server_->waitForCounter("extension_config_discovery.upstream_http_filter.bar.config_reload",
                               Eq(1));
  auto headers2 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers2, "header-key1", "test-val1");
  expectHeaderKeyAndValue(headers2, "header-key2", "test-val1");

  // Send 2nd config update.
  sendXdsResponse("foo", "2", "header-key1", "test-val2");
  sendXdsResponse("bar", "2", "header-key2", "test-val2", false, true);
  test_server_->waitForCounter("extension_config_discovery.upstream_http_filter.foo.config_reload",
                               Eq(2));
  test_server_->waitForCounter("extension_config_discovery.upstream_http_filter.bar.config_reload",
                               Eq(2));
  auto headers3 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers3, "header-key1", "test-val2");
  expectHeaderKeyAndValue(headers3, "header-key2", "test-val2");
}

TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, TwoDynamicTwoStaticFilterMixed) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter(filter_name_, true);
  addStaticFilter("bar", default_header_key_, "static-val1");
  addDynamicFilter(filter_name_, true);
  addStaticFilter("foobar", "header2", "static-val2");
  addCodecFilter();
  initialize();

  sendXdsResponse(filter_name_, "1", default_header_key_, "xds-val");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));
  auto headers = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers, default_header_key_, "xds-val,static-val1,xds-val");
  expectHeaderKeyAndValue(headers, "header2", "static-val2");
}

TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, DynamicStaticFilterMixedDifferentOrder) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addStaticFilter("bar", default_header_key_, "static-val1");
  addStaticFilter("foobar", "header2", "static-val2");
  addDynamicFilter(filter_name_, true);
  addDynamicFilter(filter_name_, true);
  addCodecFilter();
  initialize();

  sendXdsResponse(filter_name_, "1", default_header_key_, "xds-val");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));
  auto headers = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers, default_header_key_, "static-val1,xds-val,xds-val");
  expectHeaderKeyAndValue(headers, "header2", "static-val2");
}

TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, UpdateDuringConnection) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter(filter_name_, true);
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  IntegrationStreamDecoderPtr response1 =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response1->waitForEndStream());
  EXPECT_TRUE(response1->complete());
  std::unique_ptr<Http::RequestHeaderMap> headers1 =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  EXPECT_TRUE(headers1 != nullptr);

  // Expect default headers before config is updated
  expectHeaderKeyAndValue(headers1, default_header_value_);

  // Send config update.
  sendXdsResponse(filter_name_, "1", default_header_key_, "xds-val");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));

  IntegrationStreamDecoderPtr response2 =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  EXPECT_TRUE(response2->waitForEndStream());
  EXPECT_TRUE(response2->complete());
  std::unique_ptr<Http::RequestHeaderMap> headers2 =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  EXPECT_TRUE(headers2 != nullptr);

  // Expect default headers before config is updated
  expectHeaderKeyAndValue(headers2, "xds-val");

  cleanupUpstreamAndDownstream();
};

// Basic ECDS config dump test with one filter.
TEST_P(DynamicRouterOrClusterFiltersIntegrationTest, BasicSuccessWithConfigDump) {
  DISABLE_IF_ADMIN_DISABLED; // Uses admin interface.
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicFilter(filter_name_, true);
  addCodecFilter();
  initialize();

  // Send 1st config update.
  sendXdsResponse(filter_name_, "1", default_header_key_, "xds-val");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));

  // Verify ECDS config dump are working correctly.
  BufferingStreamDecoderPtr response;
  EXPECT_EQ("200", request("admin", "GET", "/config_dump", response));
  EXPECT_EQ("application/json", contentType(response));
  Json::ObjectSharedPtr json = Json::Factory::loadFromString(response->body()).value();
  size_t index = 0;
  auto array = json->getObjectArray("configs").value();
  for (const Json::ObjectSharedPtr& obj_ptr : array) {
    EXPECT_TRUE(expected_types[index] == obj_ptr->getString("@type").value());
    index++;
  }

  // Validate we can parse as proto.
  envoy::admin::v3::ConfigDump config_dump;
  TestUtility::loadFromJson(response->body(), config_dump);
  EXPECT_EQ(7, config_dump.configs_size());

  // With /config_dump, the response has the format: EcdsConfigDump.
  envoy::admin::v3::EcdsConfigDump ecds_config_dump;
  std::ignore = config_dump.configs(2).UnpackTo(&ecds_config_dump);
  EXPECT_EQ("1", ecds_config_dump.ecds_filters(0).version_info());
  envoy::config::core::v3::TypedExtensionConfig filter_config;
  EXPECT_TRUE(ecds_config_dump.ecds_filters(0).ecds_filter().UnpackTo(&filter_config));
  EXPECT_EQ("foo", filter_config.name());
  test::integration::filters::AddHeaderFilterConfig http_filter_config;
  std::ignore = filter_config.typed_config().UnpackTo(&http_filter_config);
  EXPECT_EQ(default_header_key_, http_filter_config.header_key());
  EXPECT_EQ("xds-val", http_filter_config.header_value());
}

INSTANTIATE_TEST_SUITE_P(
    IpVersionsClientType, DynamicRouterOrClusterFiltersIntegrationTest,
    testing::Combine(GRPC_CLIENT_INTEGRATION_PARAMS, testing::Bool()),
    GrpcClientIntegrationParamTestWithVariantUpstreamConfig::protocolTestParamsToString);

class GrpcClientIntegrationParamTestParams
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, Grpc::ClientType>> {
public:
  static std::string protocolTestParamsToString(
      const ::testing::TestParamInfo<std::tuple<Network::Address::IpVersion, Grpc::ClientType>>&
          p) {
    return fmt::format("{}_{}", TestUtility::ipVersionToString(std::get<0>(p.param)),
                       std::get<1>(p.param) == Grpc::ClientType::GoogleGrpc ? "GoogleGrpc"
                                                                            : "EnvoyGrpc");
  }
};

class DynamicRouterAndClusterFiltersIntegrationTest
    : public GrpcClientIntegrationParamTestParams,
      public UpstreamHttpExtensionDiscoveryIntegrationTestBase {
public:
  DynamicRouterAndClusterFiltersIntegrationTest()
      : UpstreamHttpExtensionDiscoveryIntegrationTestBase(
            DynamicRouterAndClusterFiltersIntegrationTest::ipVersion(), false) {}

  Network::Address::IpVersion ipVersion() const override { return std::get<0>(GetParam()); }
  Grpc::ClientType clientType() const override { return std::get<1>(GetParam()); }
};

TEST_P(DynamicRouterAndClusterFiltersIntegrationTest, DynamicRouterAndClusterSameName) {
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicClusterFilter(filter_name_, true);
  addDynamicRouterFilter(filter_name_, true);
  addCodecClusterFilter();
  addCodecRouterFilter();
  initialize();

  // Expect default headers before config is updated.
  auto headers1 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers1, default_header_value_);

  // Send 1st config update.
  sendXdsResponse(filter_name_, "1", default_header_key_, "test-val1");
  test_server_->waitForCounter(
      "extension_config_discovery.upstream_http_filter." + filter_name_ + ".config_reload", Eq(1));
  auto headers2 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers2, "test-val1");
};

TEST_P(DynamicRouterAndClusterFiltersIntegrationTest, DynamicRouterAndClusterDifferentName) {
  two_ecds_filters_ = true;
  on_server_init_function_ = [&]() { waitXdsStream(); };
  addDynamicClusterFilter("foo", true);
  addDynamicRouterFilter("bar", true, true, false, true);
  addCodecClusterFilter();
  addCodecRouterFilter();
  initialize();

  // Expect default headers before config is updated.
  auto headers1 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers1, default_header_value_);

  // Send 1st config update.
  sendXdsResponse("foo", "1", default_header_key_, "value-from-cluster");
  sendXdsResponse("bar", "1", default_header_key_, "value-from-router", false, true);
  test_server_->waitForCounter("extension_config_discovery.upstream_http_filter.foo.config_reload",
                               Eq(1));
  test_server_->waitForCounter("extension_config_discovery.upstream_http_filter.bar.config_reload",
                               Eq(1));
  auto headers2 = sendRequestAndGetHeaders();
  expectHeaderKeyAndValue(headers2, "value-from-cluster");
};

INSTANTIATE_TEST_SUITE_P(IpVersionsClientType, DynamicRouterAndClusterFiltersIntegrationTest,
                         GRPC_CLIENT_INTEGRATION_PARAMS,
                         GrpcClientIntegrationParamTestParams::protocolTestParamsToString);

// Downstream HTTP filter that seeds initial FilterState and DynamicMetadata on the downstream
// StreamInfo during decodeHeaders, and echoes committed FilterState onto downstream response
// headers for verification.
class DownstreamSeedAndInspectFilter : public Http::PassThroughFilter {
public:
  constexpr static char name[] = "downstream-seed-and-inspect-filter";

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    auto& si = decoder_callbacks_->streamInfo();
    if (!si.filterState()->hasDataWithName("ds_shared")) {
      si.filterState()->setData("ds_shared",
                                std::make_unique<Router::StringAccessorImpl>("ds_init"),
                                StreamInfo::FilterState::LifeSpan::Request);
    }
    if (!si.filterState()->hasDataWithName("downstream_init_fs")) {
      si.filterState()->setData("downstream_init_fs",
                                std::make_unique<Router::StringAccessorImpl>("ds_initial_val"),
                                StreamInfo::FilterState::LifeSpan::Request);
    }
    if (!si.filterState()->hasDataWithName("ds_fc_override")) {
      si.filterState()->setData("ds_fc_override",
                                std::make_unique<Router::StringAccessorImpl>("ds_fc_orig"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
    }
    if (!si.filterState()->hasDataWithName("ds_req_override")) {
      si.filterState()->setData("ds_req_override",
                                std::make_unique<Router::StringAccessorImpl>("ds_req_orig"),
                                StreamInfo::FilterState::LifeSpan::Request);
    }
    if (!si.filterState()->hasDataWithName("ds_conn_init")) {
      si.filterState()->setData("ds_conn_init",
                                std::make_unique<Router::StringAccessorImpl>("ds_conn_val"),
                                StreamInfo::FilterState::LifeSpan::Connection);
    }

    if (!si.dynamicMetadata().filter_metadata().contains("ns")) {
      Protobuf::Struct meta;
      (*meta.mutable_fields())["ds_meta"].set_string_value("ds_meta_init");
      (*meta.mutable_fields())["override_meta"].set_string_value("ds_meta_orig");
      si.setDynamicMetadata("ns", meta);
    }
    return Http::FilterHeadersStatus::Continue;
  }

  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap& headers, bool) override {
    auto& si = encoder_callbacks_->streamInfo();
    // Update an existing downstream dynamic metadata key in encodeHeaders; subsequent
    // upstream encodeData/encodeTrailers/cleanUp must NOT clobber this back to "ds_meta_init".
    Protobuf::Struct meta;
    (*meta.mutable_fields())["ds_meta"].set_string_value("ds_meta_updated_in_encode_headers");
    si.setDynamicMetadata("ns", meta);

    auto add_fs_header = [&](absl::string_view header_name, absl::string_view fs_key) {
      if (const auto* obj = si.filterState()->getDataReadOnly<Router::StringAccessor>(fs_key);
          obj != nullptr) {
        headers.setCopy(Http::LowerCaseString(std::string(header_name)), obj->asString());
      } else {
        headers.setCopy(Http::LowerCaseString(std::string(header_name)), "none");
      }
    };
    add_fs_header("x-committed-ds-fc-override", "ds_fc_override");
    add_fs_header("x-committed-ds-req-override", "ds_req_override");
    add_fs_header("x-committed-attempt1-fc", "attempt1_fc");
    add_fs_header("x-committed-attempt1-req", "attempt1_req");
    add_fs_header("x-committed-attempt2-fc", "attempt2_fc");
    add_fs_header("x-committed-attempt2-req", "attempt2_req");
    add_fs_header("x-committed-encode-headers-fs", "encode_headers_fs");
    add_fs_header("x-committed-cross-retry", "cross_retry_attempts");
    add_fs_header("x-committed-local-reply-fs", "local_reply_fs");
    add_fs_header("x-committed-ds-conn-persisted", "ds_conn_persisted");
    add_fs_header("x-committed-backend-conn-persisted", "conn_persisted");
    return Http::FilterHeadersStatus::Continue;
  }

  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap& trailers) override {
    trailers.setCopy(Http::LowerCaseString("x-downstream-custom-flags-in-trailers"),
                     encoder_callbacks_->streamInfo().customFlags());
    return Http::FilterTrailersStatus::Continue;
  }
};

// Upstream HTTP filter that verifies per-attempt LifeSpan::FilterChain isolation across failed
// retries, live cross-attempt sharing of LifeSpan::Request writes in both %FILTER_STATE% and
// %UPSTREAM_FILTER_STATE%, read-through from downstream, client vs. backend LifeSpan::Connection
// split (downstream Connection on streamInfo().filterState() without flipping at onPoolReady(),
// backend Connection on upstreamInfo()->upstreamFilterState()), post-commit write-through and
// non-FilterState field sync during encodeData and encodeTrailers, and direct DynamicMetadata
// delegation to downstream StreamInfo.
class UpstreamAttemptStateFilter : public Http::PassThroughFilter, public Http::UpstreamCallbacks {
public:
  constexpr static char name[] = "upstream-attempt-state-filter";

  ~UpstreamAttemptStateFilter() override {
    // Regression guard for deferred deletion: ActiveStream is freed on to_delete_1_ before
    // ~UpstreamRequest() destroys filter_manager_ on to_delete_2_, so an RAII member or destructor
    // holding a reference to UpstreamRequest::stream_info_ must not dereference dangling
    // downstream pointers.
    if (cached_stream_info_ != nullptr) {
      auto& si = *cached_stream_info_;
      (void)si.dynamicMetadata();
      Protobuf::Struct dtor_meta;
      (*dtor_meta.mutable_fields())["dtor_meta"].set_string_value("dtor_ok");
      si.setDynamicMetadata("dtor_ns", dtor_meta);
      si.setResponseFlag(StreamInfo::CoreResponseFlag::UnauthorizedExternalService);
      si.addCustomFlag("DTOR");
      si.setResponseCodeDetails("dtor_details");
      si.setTraceReason(Tracing::Reason::Sampling);
      EXPECT_FALSE(si.parentStreamInfo().has_value());
      EXPECT_EQ(nullptr, si.getRequestHeaders());
    }
  }

  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    Http::PassThroughFilter::setDecoderFilterCallbacks(callbacks);
    callbacks.upstreamCallbacks()->addUpstreamCallbacks(*this);
    attempt_ = callbacks.streamInfo().attemptCount().value_or(1);
    stream_info_is_downstream_ =
        (&callbacks.streamInfo() == &callbacks.upstreamCallbacks()->downstreamStreamInfo());
    if (!stream_info_is_downstream_) {
      cached_stream_info_ = &callbacks.streamInfo();
    }
    has_route_in_setup_ = callbacks.streamInfo().route().has_value();
    parent_is_downstream_ = (callbacks.streamInfo().parentStreamInfo().ptr() ==
                             &callbacks.upstreamCallbacks()->downstreamStreamInfo());

    if (const auto* obj =
            callbacks.streamInfo().filterState()->getDataReadOnly<Router::StringAccessor>(
                "ds_conn_init");
        obj != nullptr) {
      pre_pool_ds_conn_init_ = std::string(obj->asString());
    }

    // Pre-pool writes during createFilterChain (before onPoolReady binds backend FilterState).
    callbacks.streamInfo().filterState()->setData(
        absl::StrCat("pre_pool_req_", attempt_),
        std::make_unique<Router::StringAccessorImpl>(absl::StrCat("pre_req_", attempt_)),
        StreamInfo::FilterState::LifeSpan::Request);
    callbacks.streamInfo().filterState()->setData(
        absl::StrCat("ds_conn_pre_pool_", attempt_),
        std::make_unique<Router::StringAccessorImpl>(absl::StrCat("ds_pre_conn_", attempt_)),
        StreamInfo::FilterState::LifeSpan::Connection);
  }

  void onHostSelected(const Upstream::HostDescriptionConstSharedPtr&) override {}

  void onUpstreamConnectionEstablished() override {
    on_conn_established_called_ = true;
    auto& si = decoder_callbacks_->streamInfo();
    if (!stream_info_is_downstream_ && si.upstreamInfo() != nullptr &&
        si.upstreamInfo()->upstreamFilterState() != nullptr) {
      const auto& ufs = *si.upstreamInfo()->upstreamFilterState();
      if (const auto* obj = ufs.getDataReadOnly<Router::StringAccessor>("conn_persisted");
          obj != nullptr) {
        seen_ufs_conn_persisted_ = std::string(obj->asString());
      }
      seen_ufs_ds_conn_init_ = ufs.hasDataWithName("ds_conn_init");
      seen_ufs_cross_retry_ = ufs.hasDataWithName("cross_retry_attempts");
      si.upstreamInfo()->upstreamFilterState()->setData(
          "conn_persisted",
          std::make_unique<Router::StringAccessorImpl>(
              absl::StrCat("conn_from_attempt_", attempt_)),
          StreamInfo::FilterState::LifeSpan::Connection);
    }
    if (request_headers_ != nullptr) {
      stampUfsHeaders(*request_headers_);
    }
  }

  void onDestroy() override { request_headers_ = nullptr; }

  void stampUfsHeaders(Http::RequestHeaderMap& headers) const {
    headers.setCopy(Http::LowerCaseString("x-seen-ufs-conn-persisted"), seen_ufs_conn_persisted_);
    headers.setCopy(Http::LowerCaseString("x-seen-ufs-ds-conn-init"),
                    seen_ufs_ds_conn_init_ ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-seen-ufs-cross-retry"),
                    seen_ufs_cross_retry_ ? "true" : "false");
  }

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers, bool) override {
    request_headers_ = &headers;
    auto& si = decoder_callbacks_->streamInfo();
    auto& ds_si = decoder_callbacks_->upstreamCallbacks()->downstreamStreamInfo();

    headers.setCopy(Http::LowerCaseString("x-stream-info-is-downstream"),
                    stream_info_is_downstream_ ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-has-route-in-setup"),
                    has_route_in_setup_ ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-parent-is-downstream"),
                    parent_is_downstream_ ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-dynamic-metadata-delegates-to-downstream"),
                    (&si.dynamicMetadata() == &ds_si.dynamicMetadata()) ? "true" : "false");

    auto get_fs_str = [&](const StreamInfo::FilterState& fs, absl::string_view key) -> std::string {
      if (const auto* obj = fs.getDataReadOnly<Router::StringAccessor>(key); obj != nullptr) {
        return std::string(obj->asString());
      }
      return "none";
    };

    headers.setCopy(Http::LowerCaseString("x-pre-pool-ds-conn-init"), pre_pool_ds_conn_init_);
    headers.setCopy(Http::LowerCaseString("x-post-pool-ds-conn-init"),
                    get_fs_str(*si.filterState(), "ds_conn_init"));
    headers.setCopy(Http::LowerCaseString("x-seen-ds-conn-persisted"),
                    get_fs_str(*si.filterState(), "ds_conn_persisted"));
    headers.setCopy(Http::LowerCaseString("x-seen-conn-on-main-fs"),
                    si.filterState()->hasDataWithName("conn_persisted") ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-seen-ds-shared"),
                    get_fs_str(*si.filterState(), "ds_shared"));
    headers.setCopy(Http::LowerCaseString("x-seen-ds-fc-override"),
                    get_fs_str(*si.filterState(), "ds_fc_override"));
    headers.setCopy(Http::LowerCaseString("x-seen-ds-req-override"),
                    get_fs_str(*si.filterState(), "ds_req_override"));
    headers.setCopy(Http::LowerCaseString("x-seen-attempt1-fc"),
                    si.filterState()->hasDataWithName("attempt1_fc") ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-seen-attempt1-req"),
                    si.filterState()->hasDataWithName("attempt1_req") ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-seen-attempt2-fc"),
                    si.filterState()->hasDataWithName("attempt2_fc") ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-seen-attempt2-req"),
                    si.filterState()->hasDataWithName("attempt2_req") ? "true" : "false");
    headers.setCopy(Http::LowerCaseString("x-seen-cross-retry"),
                    get_fs_str(*si.filterState(), "cross_retry_attempts"));

    if (on_conn_established_called_) {
      stampUfsHeaders(headers);
    }

    // Read DynamicMetadata on the upstream attempt StreamInfo (delegates directly to downstream).
    std::string seen_ds_meta = "none";
    std::string seen_override_meta = "none";
    bool seen_attempt1_meta = false;
    const auto& fm = si.dynamicMetadata().filter_metadata();
    if (auto it = fm.find("ns"); it != fm.end()) {
      const auto& fields = it->second.fields();
      if (auto fit = fields.find("ds_meta"); fit != fields.end()) {
        seen_ds_meta = fit->second.string_value();
      }
      if (auto fit = fields.find("override_meta"); fit != fields.end()) {
        seen_override_meta = fit->second.string_value();
      }
      seen_attempt1_meta = fields.contains("attempt1_meta");
    }
    headers.setCopy(Http::LowerCaseString("x-seen-ds-meta"), seen_ds_meta);
    headers.setCopy(Http::LowerCaseString("x-seen-override-meta"), seen_override_meta);
    headers.setCopy(Http::LowerCaseString("x-seen-attempt1-meta"),
                    seen_attempt1_meta ? "true" : "false");

    // Mutate Request-lifespan FilterState directly on si.filterState() (shared live across
    // upstream attempts on both %FILTER_STATE% and %UPSTREAM_FILTER_STATE%).
    const std::string prev_cross = get_fs_str(*si.filterState(), "cross_retry_attempts");
    const std::string next_cross =
        (prev_cross == "none") ? absl::StrCat(attempt_) : absl::StrCat(prev_cross, ",", attempt_);
    si.filterState()->setData("cross_retry_attempts",
                              std::make_unique<Router::StringAccessorImpl>(next_cross),
                              StreamInfo::FilterState::LifeSpan::Request);

    // Mutate Connection-lifespan state on si.filterState() (targets downstream client connection).
    si.filterState()->setData("ds_conn_persisted",
                              std::make_unique<Router::StringAccessorImpl>(
                                  absl::StrCat("ds_conn_from_attempt_", attempt_)),
                              StreamInfo::FilterState::LifeSpan::Connection);

    if (!headers.get(Http::LowerCaseString("x-trigger-upstream-local-reply")).empty()) {
      si.filterState()->setData(
          "local_reply_fs",
          std::make_unique<Router::StringAccessorImpl>("fs_from_upstream_local_reply"),
          StreamInfo::FilterState::LifeSpan::FilterChain);
      Protobuf::Struct meta;
      (*meta.mutable_fields())["local_reply_meta"].set_string_value(
          "meta_from_upstream_local_reply");
      si.setDynamicMetadata("ns", meta);
      decoder_callbacks_->sendLocalReply(Http::Code::Forbidden, "denied_by_upstream_filter",
                                         nullptr, std::nullopt, "upstream_filter_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    }

    // Mutate per-attempt FilterState and DynamicMetadata.
    if (attempt_ == 1) {
      si.filterState()->setData("attempt1_fc",
                                std::make_unique<Router::StringAccessorImpl>("v1_fc"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("attempt1_req",
                                std::make_unique<Router::StringAccessorImpl>("v1_req"),
                                StreamInfo::FilterState::LifeSpan::Request);
      si.filterState()->setData("ds_fc_override",
                                std::make_unique<Router::StringAccessorImpl>("v1_fc_override"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("ds_req_override",
                                std::make_unique<Router::StringAccessorImpl>("v1_req_override"),
                                StreamInfo::FilterState::LifeSpan::Request);
      Protobuf::Struct meta;
      (*meta.mutable_fields())["attempt1_meta"].set_string_value("m1");
      (*meta.mutable_fields())["override_meta"].set_string_value("m1_override");
      si.setDynamicMetadata("ns", meta);
    } else {
      si.filterState()->setData("attempt2_fc",
                                std::make_unique<Router::StringAccessorImpl>("v2_fc"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("attempt2_req",
                                std::make_unique<Router::StringAccessorImpl>("v2_req"),
                                StreamInfo::FilterState::LifeSpan::Request);
      si.filterState()->setData("ds_fc_override",
                                std::make_unique<Router::StringAccessorImpl>("v2_fc_override"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("ds_req_override",
                                std::make_unique<Router::StringAccessorImpl>("v2_req_override"),
                                StreamInfo::FilterState::LifeSpan::Request);
      Protobuf::Struct meta;
      (*meta.mutable_fields())["attempt2_meta"].set_string_value("m2");
      (*meta.mutable_fields())["override_meta"].set_string_value("m2_override");
      si.setDynamicMetadata("ns", meta);
    }

    return Http::FilterHeadersStatus::Continue;
  }

  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap&, bool) override {
    auto& si = encoder_callbacks_->streamInfo();
    si.filterState()->setData(
        "encode_headers_fs",
        std::make_unique<Router::StringAccessorImpl>(absl::StrCat("eh_attempt_", attempt_)),
        StreamInfo::FilterState::LifeSpan::Request);
    Protobuf::Struct meta;
    (*meta.mutable_fields())["eh_meta"].set_string_value(absl::StrCat("eh_m_", attempt_));
    si.setDynamicMetadata("ns", meta);
    return Http::FilterHeadersStatus::Continue;
  }

  Http::FilterDataStatus encodeData(Buffer::Instance&, bool) override {
    auto& si = encoder_callbacks_->streamInfo();
    si.filterState()->setData(
        "post_commit_data_fs",
        std::make_unique<Router::StringAccessorImpl>(absl::StrCat("data_attempt_", attempt_)),
        StreamInfo::FilterState::LifeSpan::FilterChain);
    si.addCustomFlag(absl::StrCat("DATA_", attempt_));
    // Also exercise direct mutable_filter_metadata() mutation during encodeData.
    (*(*si.dynamicMetadata().mutable_filter_metadata())["ns"].mutable_fields())["data_meta"]
        .set_string_value(absl::StrCat("data_m_", attempt_));
    return Http::FilterDataStatus::Continue;
  }

  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap&) override {
    auto& si = encoder_callbacks_->streamInfo();
    si.filterState()->setData(
        "post_commit_trailer_fs",
        std::make_unique<Router::StringAccessorImpl>(absl::StrCat("trailer_attempt_", attempt_)),
        StreamInfo::FilterState::LifeSpan::Request);
    si.addCustomFlag(absl::StrCat("TRAILER_", attempt_));
    Protobuf::Struct meta;
    (*meta.mutable_fields())["trailer_meta"].set_string_value(absl::StrCat("trailer_m_", attempt_));
    si.setDynamicMetadata("ns", meta);
    return Http::FilterTrailersStatus::Continue;
  }

private:
  StreamInfo::StreamInfo* cached_stream_info_{nullptr};
  Http::RequestHeaderMap* request_headers_{nullptr};
  uint32_t attempt_{1};
  bool stream_info_is_downstream_{false};
  bool has_route_in_setup_{false};
  bool parent_is_downstream_{false};
  bool on_conn_established_called_{false};
  bool seen_ufs_ds_conn_init_{false};
  bool seen_ufs_cross_retry_{false};
  std::string seen_ufs_conn_persisted_{"none"};
  std::string pre_pool_ds_conn_init_{"none"};
};

class UpstreamFilterStateIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>>,
      public UpstreamHttpFilterIntegrationTestBase {
public:
  UpstreamFilterStateIntegrationTest()
      : UpstreamHttpFilterIntegrationTestBase(std::get<0>(GetParam()), std::get<1>(GetParam())) {
    autonomous_upstream_ = false;
  }

  void configureRetryAndFilters(uint32_t num_retries, const std::string& access_log_path,
                                const std::string& upstream_log_path = "") {
    config_helper_.prependFilter(R"EOF(
name: downstream-seed-and-inspect-filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.DownstreamSeedAndInspectFilterConfig
)EOF",
                                 true);
    addStaticTypedConfigFilter(UpstreamAttemptStateFilter::name,
                               test::integration::filters::AttemptStateTestFilterConfig());
    addCodecFilter();

    config_helper_.addConfigModifier(
        [num_retries, access_log_path, upstream_log_path](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          auto* route = hcm.mutable_route_config()
                            ->mutable_virtual_hosts(0)
                            ->mutable_routes(0)
                            ->mutable_route();
          route->mutable_timeout()->set_seconds(60);
          auto* retry_policy = route->mutable_retry_policy();
          retry_policy->set_retry_on("5xx,connect-failure,refused-stream");
          retry_policy->mutable_num_retries()->set_value(num_retries);
          retry_policy->mutable_per_try_timeout()->set_seconds(30);
          retry_policy->mutable_retry_back_off()->mutable_base_interval()->set_nanos(1000000);

          if (!upstream_log_path.empty()) {
            HttpFilterProto& router_filter = *hcm.mutable_http_filters()->rbegin();
            ASSERT_EQ(router_filter.name(), "envoy.filters.http.router");
            envoy::extensions::filters::http::router::v3::Router router;
            std::ignore = router_filter.typed_config().UnpackTo(&router);
            auto* upstream_log = router.add_upstream_log();
            upstream_log->set_name("envoy.access_loggers.file");
            envoy::extensions::access_loggers::file::v3::FileAccessLog up_file_log;
            up_file_log.set_path(upstream_log_path);
            up_file_log.mutable_log_format()->mutable_text_format_source()->set_inline_string(
                "up_fs_a1=%FILTER_STATE(attempt1_fc:PLAIN)%|"
                "up_fs_a2=%FILTER_STATE(attempt2_fc:PLAIN)%|"
                "up_fs_a1_req=%FILTER_STATE(attempt1_req:PLAIN)%|"
                "up_fs_a2_req=%FILTER_STATE(attempt2_req:PLAIN)%|"
                "up_ufs_conn=%UPSTREAM_FILTER_STATE(conn_persisted:PLAIN)%\n");
            std::ignore = upstream_log->mutable_typed_config()->PackFrom(up_file_log);
            std::ignore = router_filter.mutable_typed_config()->PackFrom(router);
          }

          auto* access_log = hcm.add_access_log();
          access_log->set_name("envoy.access_loggers.file");
          envoy::extensions::access_loggers::file::v3::FileAccessLog file_log;
          file_log.set_path(access_log_path);
          file_log.mutable_log_format()->mutable_text_format_source()->set_inline_string(
              "fs_ds_init=%FILTER_STATE(downstream_init_fs:PLAIN)%|"
              "ufs_ds_init=%UPSTREAM_FILTER_STATE(downstream_init_fs:PLAIN)%|"
              "fs_ds_conn=%FILTER_STATE(ds_conn_persisted:PLAIN)%|"
              "ufs_ds_conn=%UPSTREAM_FILTER_STATE(ds_conn_persisted:PLAIN)%|"
              "fs_ds_pre2=%FILTER_STATE(ds_conn_pre_pool_2:PLAIN)%|"
              "ufs_ds_pre2=%UPSTREAM_FILTER_STATE(ds_conn_pre_pool_2:PLAIN)%|"
              "fs_conn=%FILTER_STATE(conn_persisted:PLAIN)%|"
              "ufs_conn=%UPSTREAM_FILTER_STATE(conn_persisted:PLAIN)%|"
              "fs_fc_override=%FILTER_STATE(ds_fc_override:PLAIN)%|"
              "fs_req_override=%FILTER_STATE(ds_req_override:PLAIN)%|"
              "fs_a1=%FILTER_STATE(attempt1_fc:PLAIN)%|"
              "fs_a1_req=%FILTER_STATE(attempt1_req:PLAIN)%|"
              "fs_a2=%FILTER_STATE(attempt2_fc:PLAIN)%|"
              "fs_a2_req=%FILTER_STATE(attempt2_req:PLAIN)%|"
              "fs_pre1=%FILTER_STATE(pre_pool_req_1:PLAIN)%|"
              "fs_pre2=%FILTER_STATE(pre_pool_req_2:PLAIN)%|"
              "fs_eh=%FILTER_STATE(encode_headers_fs:PLAIN)%|"
              "fs_data=%FILTER_STATE(post_commit_data_fs:PLAIN)%|"
              "fs_trailer=%FILTER_STATE(post_commit_trailer_fs:PLAIN)%|"
              "fs_cross=%FILTER_STATE(cross_retry_attempts:PLAIN)%|"
              "ufs_cross=%UPSTREAM_FILTER_STATE(cross_retry_attempts:PLAIN)%|"
              "fs_local_reply=%FILTER_STATE(local_reply_fs:PLAIN)%|"
              "ufs_a1_req=%UPSTREAM_FILTER_STATE(attempt1_req:PLAIN)%|"
              "ufs_a2_req=%UPSTREAM_FILTER_STATE(attempt2_req:PLAIN)%|"
              "ufs_a2=%UPSTREAM_FILTER_STATE(attempt2_fc:PLAIN)%|"
              "cflags=%CUSTOM_FLAGS%|"
              "meta_ds=%DYNAMIC_METADATA(ns:ds_meta)%|"
              "meta_override=%DYNAMIC_METADATA(ns:override_meta)%|"
              "meta_a1=%DYNAMIC_METADATA(ns:attempt1_meta)%|"
              "meta_a2=%DYNAMIC_METADATA(ns:attempt2_meta)%|"
              "meta_eh=%DYNAMIC_METADATA(ns:eh_meta)%|"
              "meta_data=%DYNAMIC_METADATA(ns:data_meta)%|"
              "meta_local_reply=%DYNAMIC_METADATA(ns:local_reply_meta)%|"
              "meta_trailer=%DYNAMIC_METADATA(ns:trailer_meta)%\n");
          std::ignore = access_log->mutable_typed_config()->PackFrom(file_log);
        });
  }

  UniqueSimpleFilterConfig<DownstreamSeedAndInspectFilter,
                           test::integration::filters::DownstreamSeedAndInspectFilterConfig>
      ds_filter_config_;
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> ds_registration_{
      ds_filter_config_};
  UniqueSimpleFilterConfig<UpstreamAttemptStateFilter,
                           test::integration::filters::AttemptStateTestFilterConfig>
      up_filter_config_;
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> up_registration_{
      up_filter_config_};
};

TEST_P(UpstreamFilterStateIntegrationTest,
       RetryIsolationWinningAttemptCommitAndPostCommitWriteThrough) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  auto upstream_log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/2, log_file, upstream_log_file);
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Attempt 1 arrives at upstream on a cold connection pool.
  waitForNextUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-stream-info-is-downstream", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-has-route-in-setup", "true"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-parent-is-downstream", "true"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-dynamic-metadata-delegates-to-downstream", "true"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-pre-pool-ds-conn-init", "ds_conn_val"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-post-pool-ds-conn-init", "ds_conn_val"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ufs-ds-conn-init", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-conn-persisted", "none"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-conn-on-main-fs", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ufs-conn-persisted", "none"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-shared", "ds_init"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-fc-override", "ds_fc_orig"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-seen-ds-req-override", "ds_req_orig"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-fc", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-req", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-cross-retry", "none"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ufs-cross-retry", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-meta", "ds_meta_init"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-override-meta", "ds_meta_orig"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-meta", "false"));

  // Attempt 1 fails with 503 and triggers retry.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
  upstream_request_->encodeData(10, true);
  EXPECT_TRUE(upstream_request_->complete());

  // Attempt 2 arrives on the same HTTP/2 upstream connection.
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Verify Attempt 2 does NOT see Attempt 1's discarded FilterChain FilterState, DOES see initial
  // downstream state via read-through and Attempt 1's LifeSpan::Request writes on
  // si.filterState(), DOES see downstream Connection FilterState on si.filterState() without
  // seeing backend Connection FilterState there, DOES see backend Connection FilterState via
  // upstreamInfo()->upstreamFilterState(), and sees DynamicMetadata delegated directly to
  // downstream StreamInfo.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-shared", "ds_init"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-fc-override", "ds_fc_orig"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-seen-ds-req-override", "v1_req_override"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-fc", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-req", "true"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-seen-ds-conn-persisted", "ds_conn_from_attempt_1"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-conn-on-main-fs", "false"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-seen-ufs-conn-persisted", "conn_from_attempt_1"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-cross-retry", "1"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ufs-cross-retry", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-meta", "ds_meta_init"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-override-meta", "m1_override"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-meta", "true"));

  // Attempt 2 succeeds with 200 headers, body, and trailers.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  upstream_request_->encodeData(16, false);
  upstream_request_->encodeTrailers(Http::TestResponseTrailerMapImpl{{"x-up-trailer", "1"}});
  EXPECT_TRUE(upstream_request_->complete());

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Downstream response filter observed winning Attempt 2's committed FilterChain state, shared
  // Request FilterState across attempts, and downstream Connection FilterState during
  // encodeHeaders, while failed Attempt 1's FilterChain state was discarded and backend Connection
  // FilterState remained upstream-only.
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-ds-fc-override", "v2_fc_override"));
  EXPECT_THAT(response->headers(),
              ContainsHeader("x-committed-ds-req-override", "v2_req_override"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt1-fc", "none"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt1-req", "v1_req"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-fc", "v2_fc"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-req", "v2_req"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-encode-headers-fs", "eh_attempt_2"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-cross-retry", "1,2"));
  EXPECT_THAT(response->headers(),
              ContainsHeader("x-committed-ds-conn-persisted", "ds_conn_from_attempt_2"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-backend-conn-persisted", "none"));
  ASSERT_NE(response->trailers(), nullptr);
  EXPECT_THAT(*response->trailers(),
              ContainsHeader("x-downstream-custom-flags-in-trailers", "DATA_2,TRAILER_2"));

  cleanupUpstreamAndDownstream();

  // Verify router.upstream_log logs per-attempt upstream HTTP filter state via %FILTER_STATE%
  // alongside backend L4 connection state via %UPSTREAM_FILTER_STATE% for both failed Attempt 1
  // and winning Attempt 2.
  const std::string up_log_1 =
      waitForAccessLog(upstream_log_file, 0, /*allow_excess_entries=*/true);
  EXPECT_THAT(up_log_1, testing::HasSubstr("up_fs_a1=v1_fc|"));
  EXPECT_THAT(up_log_1, testing::HasSubstr("up_fs_a2=-|"));
  EXPECT_THAT(up_log_1, testing::HasSubstr("up_fs_a1_req=v1_req|"));
  EXPECT_THAT(up_log_1, testing::HasSubstr("up_fs_a2_req=-|"));
  EXPECT_THAT(up_log_1, testing::HasSubstr("up_ufs_conn=conn_from_attempt_1"));

  const std::string up_log_2 = waitForAccessLog(upstream_log_file, 1);
  EXPECT_THAT(up_log_2, testing::HasSubstr("up_fs_a1=-|"));
  EXPECT_THAT(up_log_2, testing::HasSubstr("up_fs_a2=v2_fc|"));
  EXPECT_THAT(up_log_2, testing::HasSubstr("up_fs_a1_req=v1_req|"));
  EXPECT_THAT(up_log_2, testing::HasSubstr("up_fs_a2_req=v2_req|"));
  EXPECT_THAT(up_log_2, testing::HasSubstr("up_ufs_conn=conn_from_attempt_2"));

  // Verify downstream access log formatters (%FILTER_STATE%, %UPSTREAM_FILTER_STATE%,
  // %CUSTOM_FLAGS%, %DYNAMIC_METADATA%) include post-commit write-through and field sync from
  // encodeData and encodeTrailers, while %UPSTREAM_FILTER_STATE% remains backend L4 connection
  // FilterState only.
  const std::string log_line = waitForAccessLog(log_file);
  EXPECT_THAT(log_line, testing::HasSubstr("fs_ds_init=ds_initial_val|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_ds_init=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_ds_conn=ds_conn_from_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_ds_conn=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_ds_pre2=ds_pre_conn_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_ds_pre2=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_conn=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_conn=conn_from_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_fc_override=v2_fc_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_req_override=v2_req_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1_req=v1_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2=v2_fc|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2_req=v2_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_pre1=pre_req_1|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_pre2=pre_req_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_eh=eh_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_data=data_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_trailer=trailer_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_cross=1,2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_cross=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a1_req=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a2_req=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a2=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("cflags=DATA_2,TRAILER_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_ds=ds_meta_updated_in_encode_headers|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_override=m2_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_a1=m1|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_a2=m2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_eh=eh_m_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_data=data_m_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_trailer=trailer_m_2"));
}

// Verifies that across retries and an internal redirect (302), LifeSpan::Request FilterState
// written by both upstream attempts survives recreateStream() onto the redirected upstream request
// while LifeSpan::FilterChain FilterState does not.
TEST_P(UpstreamFilterStateIntegrationTest,
       InternalRedirectPreservesCommittedRequestFilterStateAndDropsFilterChain) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/1, log_file);
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* redirect_policy = hcm.mutable_route_config()
                                    ->mutable_virtual_hosts(0)
                                    ->mutable_routes(0)
                                    ->mutable_route()
                                    ->mutable_internal_redirect_policy();
        redirect_policy->add_redirect_response_codes(302);
      });
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Attempt 1 fails with 503; its FilterChain writes are discarded while Request writes persist.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
  upstream_request_->encodeData(10, true);
  EXPECT_TRUE(upstream_request_->complete());

  // Attempt 2 returns a valid 302 internal redirect.
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "302"}, {"location", "http://host/redirected"}},
      true);
  EXPECT_TRUE(upstream_request_->complete());

  // Redirected upstream request arrives: Request FilterState from Attempts 1 and 2 survived
  // recreateStream(), while FilterChain FilterState from both attempts did not.
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("/redirected", upstream_request_->headers().getPathValue());
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-fc", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-req", "true"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt2-fc", "false"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt2-req", "true"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-fc-override", "ds_fc_orig"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-seen-ds-req-override", "v2_req_override"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-cross-retry", "1,2"));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  EXPECT_TRUE(upstream_request_->complete());

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-fc", "none"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-req", "v2_req"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-cross-retry", "1,2,1"));

  cleanupUpstreamAndDownstream();
}

TEST_P(UpstreamFilterStateIntegrationTest, ClientVsBackendConnectionFilterStateSplit) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/0, log_file);
  initialize();

  // Request 1 on client connection 1 opens backend connection 1.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-conn-persisted", "none"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ufs-conn-persisted", "none"));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("200", response1->headers().getStatusValue());

  // Close backend connection 1 while keeping downstream client connection 1 open.
  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();

  // Request 2 on the same downstream client connection 1 opens a new backend connection 2:
  // downstream Connection FilterState persists, while backend Connection FilterState is fresh.
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-seen-ds-conn-persisted", "ds_conn_from_attempt_1"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ufs-conn-persisted", "none"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-conn-on-main-fs", "false"));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());

  // Close downstream client connection 1 while keeping warm backend connection 2 open.
  codec_client_->close();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Request 3 on new downstream client connection 2 reuses warm backend connection 2:
  // downstream Connection FilterState is fresh, while backend Connection FilterState persists on
  // upstreamInfo()->upstreamFilterState() without leaking onto streamInfo().filterState().
  auto response3 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-ds-conn-persisted", "none"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-seen-ufs-conn-persisted", "conn_from_attempt_1"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-conn-on-main-fs", "false"));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response3->waitForEndStream());
  EXPECT_EQ("200", response3->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

TEST_P(UpstreamFilterStateIntegrationTest, UpstreamFilterSendLocalReplyCommitsStateToDownstream) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/1, log_file);
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy(Http::LowerCaseString("x-trigger-upstream-local-reply"), "true");
  auto response = codec_client_->makeHeaderOnlyRequest(request_headers);

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("403", response->headers().getStatusValue());
  EXPECT_THAT(response->headers(),
              ContainsHeader("x-committed-local-reply-fs", "fs_from_upstream_local_reply"));

  cleanupUpstreamAndDownstream();

  const std::string log_line = waitForAccessLog(log_file);
  EXPECT_THAT(log_line, testing::HasSubstr("fs_local_reply=fs_from_upstream_local_reply|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_local_reply=meta_from_upstream_local_reply|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_ds=ds_meta_updated_in_encode_headers|"));
}

TEST_P(UpstreamFilterStateIntegrationTest, ExhaustedRetriesCommitsFinalFailedAttemptState) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/1, log_file);
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Attempt 1 fails with 503 and triggers the single allowed retry.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
  upstream_request_->encodeData(10, true);
  EXPECT_TRUE(upstream_request_->complete());

  // Attempt 2 also fails with 503; retries are now exhausted and 503 is forwarded downstream.
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
  upstream_request_->encodeData(10, true);
  EXPECT_TRUE(upstream_request_->complete());

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());

  // Final failed Attempt 2's FilterChain state is committed alongside the shared Request state;
  // Attempt 1's FilterChain FilterState was discarded.
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-ds-fc-override", "v2_fc_override"));
  EXPECT_THAT(response->headers(),
              ContainsHeader("x-committed-ds-req-override", "v2_req_override"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt1-fc", "none"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt1-req", "v1_req"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-fc", "v2_fc"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-req", "v2_req"));

  cleanupUpstreamAndDownstream();

  const std::string log_line = waitForAccessLog(log_file);
  EXPECT_THAT(log_line, testing::HasSubstr("fs_fc_override=v2_fc_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_req_override=v2_req_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1_req=v1_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2=v2_fc|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2_req=v2_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_data=data_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("cflags=DATA_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_override=m2_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_a1=m1|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_a2=m2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("meta_data=data_m_2|"));
}

TEST_P(UpstreamFilterStateIntegrationTest, LegacyBehaviorWhenRuntimeGuardDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.upstream_http_filters_use_upstream_stream_info", "false");
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/1, log_file);
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-stream-info-is-downstream", "true"));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
  upstream_request_->encodeData(10, true);
  EXPECT_TRUE(upstream_request_->complete());

  // With the runtime guard disabled, streamInfo() aliases downstream StreamInfo so Attempt 1's
  // FilterChain FilterState also leaked onto downstream.
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-stream-info-is-downstream", "true"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-fc", "true"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-seen-attempt1-req", "true"));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// Guards against committing a hedged attempt's FilterState before internal-redirect validation
// succeeds when a soft-timed-out attempt returns a redirect status without Location.
TEST_P(UpstreamFilterStateIntegrationTest,
       HedgedFailedInternalRedirectDoesNotLeakDiscardedAttemptState) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/1, log_file);
  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    auto* route =
        hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0)->mutable_route();
    route->mutable_hedge_policy()->set_hedge_on_per_try_timeout(true);
    auto* retry_policy = route->mutable_retry_policy();
    retry_policy->set_retry_on("5xx,retriable-status-codes");
    retry_policy->add_retriable_status_codes(302);
    retry_policy->mutable_per_try_timeout()->set_seconds(0);
    retry_policy->mutable_per_try_timeout()->set_nanos(50000000); // 50ms
    auto* redirect_policy = route->mutable_internal_redirect_policy();
    redirect_policy->add_redirect_response_codes(302);
  });
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Attempt 1 arrives; let per-try timeout launch hedged Attempt 2 on the same connection.
  waitForNextUpstreamRequest();
  FakeStreamPtr hedged_stream;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, hedged_stream));
  ASSERT_TRUE(hedged_stream->waitForEndStream(*dispatcher_));

  // Soft-timed-out Attempt 1 returns 302 without Location (setupRedirect fails); router discards
  // Attempt 1 without committing its FilterState because hedged Attempt 2 is still active.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "302"}}, true);

  // Hedged Attempt 2 wins with 200 OK.
  hedged_stream->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt1-fc", "none"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt1-req", "v1_req"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-fc", "v2_fc"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-attempt2-req", "v2_req"));
  EXPECT_THAT(response->headers(), ContainsHeader("x-committed-ds-fc-override", "v2_fc_override"));
  EXPECT_THAT(response->headers(),
              ContainsHeader("x-committed-ds-req-override", "v2_req_override"));

  cleanupUpstreamAndDownstream();

  const std::string log_line = waitForAccessLog(log_file);
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1_req=v1_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2=v2_fc|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2_req=v2_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_conn=conn_from_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a1_req=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a2_req=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a2=-|"));
}

// Guards against dropping all FilterChain state on client abort when multiple hedged attempts are
// simultaneously in flight (resetAll() commits the newest attempt, matching onResponseTimeout()).
TEST_P(UpstreamFilterStateIntegrationTest, HedgedClientAbortCommitsNewestInFlightAttemptState) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/1, log_file);
  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    auto* route =
        hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0)->mutable_route();
    route->mutable_hedge_policy()->set_hedge_on_per_try_timeout(true);
    route->mutable_retry_policy()->mutable_per_try_timeout()->set_seconds(0);
    route->mutable_retry_policy()->mutable_per_try_timeout()->set_nanos(50000000); // 50ms
  });
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);

  // Wait until both Attempt 1 and hedged Attempt 2 are active simultaneously.
  waitForNextUpstreamRequest();
  FakeStreamPtr hedged_stream;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, hedged_stream));
  ASSERT_TRUE(hedged_stream->waitForEndStream(*dispatcher_));

  // Client aborts downstream stream while both hedged attempts are awaiting headers.
  codec_client_->sendReset(encoder_decoder.first);
  ASSERT_TRUE(upstream_request_->waitForReset());
  ASSERT_TRUE(hedged_stream->waitForReset());

  cleanupUpstreamAndDownstream();

  const std::string log_line = waitForAccessLog(log_file);
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1_req=v1_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2=v2_fc|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a2_req=v2_req|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_fc_override=v2_fc_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("fs_req_override=v2_req_override|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_conn=conn_from_attempt_2|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a1_req=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a2_req=-|"));
  EXPECT_THAT(log_line, testing::HasSubstr("ufs_a2=-|"));
}

// Guards against dangling raw StreamInfo* pointers when ActiveStream is freed on to_delete_1_
// before ~UpstreamRequest() runs ~UpstreamAttemptStateFilter() on to_delete_2_.
TEST_P(UpstreamFilterStateIntegrationTest,
       UpstreamFilterDestructorAfterDownstreamResetDoesNotDangle) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  configureRetryAndFilters(/*num_retries=*/0, log_file);
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);

  waitForNextUpstreamRequest();
  codec_client_->sendReset(encoder_decoder.first);
  ASSERT_TRUE(upstream_request_->waitForReset());

  cleanupUpstreamAndDownstream();

  const std::string log_line = waitForAccessLog(log_file);
  EXPECT_THAT(log_line, testing::HasSubstr("fs_a1=v1_fc|"));
}

// Dual HTTP filter that enforces a 1-request-per-downstream-connection budget on
// streamInfo().filterState() at LifeSpan::Connection, mirroring LocalRateLimit's
// upstream/downstream key split so downstream and upstream instances do not share a single token
// bucket.
class DualPerConnectionBudgetFilter : public Http::PassThroughFilter {
public:
  constexpr static char name[] = "dual-per-connection-budget-filter";

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    const absl::string_view key = decoder_callbacks_->upstreamCallbacks().has_value()
                                      ? "upstream_per_connection_budget"
                                      : "per_connection_budget";
    auto& fs = *decoder_callbacks_->streamInfo().filterState();
    if (fs.hasDataWithName(key)) {
      decoder_callbacks_->sendLocalReply(Http::Code::TooManyRequests, "per_conn_budget_exhausted",
                                         nullptr, std::nullopt, "per_conn_budget_exhausted");
      return Http::FilterHeadersStatus::StopIteration;
    }
    fs.setData(key, std::make_unique<Router::StringAccessorImpl>("used"),
               StreamInfo::FilterState::LifeSpan::Connection);
    return Http::FilterHeadersStatus::Continue;
  }
};

// Guards against dual-filter key collisions when a per-downstream-connection filter is configured
// on both the downstream HCM chain and the upstream HTTP filter chain.
TEST_P(UpstreamFilterStateIntegrationTest,
       DualDownstreamAndUpstreamPerConnectionLocalRateLimitUsesIndependentBuckets) {
  UniqueSimpleFilterConfig<DualPerConnectionBudgetFilter,
                           test::integration::filters::DualPerConnectionBudgetFilterConfig>
      dual_budget_config;
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> ds_budget_reg(
      dual_budget_config);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> up_budget_reg(
      dual_budget_config);

  autonomous_upstream_ = true;
  config_helper_.prependFilter(R"EOF(
name: dual-per-connection-budget-filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.DualPerConnectionBudgetFilterConfig
)EOF",
                               true);
  addStaticTypedConfigFilter(DualPerConnectionBudgetFilter::name,
                             test::integration::filters::DualPerConnectionBudgetFilterConfig());
  addCodecFilter();
  initialize();

  // Connection 1, Request 1: both 1-token per-connection buckets allow the request independently.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ("200", response1->headers().getStatusValue());

  // Connection 1, Request 2: rate-limited on the same downstream connection.
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("429", response2->headers().getStatusValue());

  // Connection 2, Request 1: fresh per-connection buckets allow the request.
  codec_client_->close();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response3 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response3->waitForEndStream());
  EXPECT_EQ("200", response3->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

INSTANTIATE_TEST_SUITE_P(
    IpVersions, UpstreamFilterStateIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()));

} // namespace
} // namespace Envoy
