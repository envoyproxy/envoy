#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "envoy/buffer/buffer.h"
#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/event/dispatcher.h"
#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/grpc/status.h"
#include "envoy/http/codec.h"
#include "envoy/http/codes.h"
#include "envoy/http/filter.h"
#include "envoy/http/filter_factory.h"
#include "envoy/http/header_map.h"
#include "envoy/http/metadata_interface.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/filter_config.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/upstream/retry.h"

#include "source/common/common/macros.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"

#include "test/config/utility.h"
#include "test/integration/fake_upstream.h"
#include "test/integration/filters/add_header_filter.pb.h"
#include "test/integration/filters/repick_cluster_filter.h"
#include "test/integration/filters/test_filters.pb.h"
#include "test/integration/http_integration.h"
#include "test/integration/test_host_predicate.pb.h"
#include "test/mocks/http/mocks.h"
#include "test/test_common/registry.h"

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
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

namespace {

struct BidirectionalWatermarkCounts {
  absl::Mutex mutex;
  int upstream_high ABSL_GUARDED_BY(mutex){0};
  int upstream_low ABSL_GUARDED_BY(mutex){0};
  int downstream_high ABSL_GUARDED_BY(mutex){0};
  int downstream_low ABSL_GUARDED_BY(mutex){0};
  int encoder_continued ABSL_GUARDED_BY(mutex){0};

  enum class Mode {
    ObserveOnly,
    PrePoolEncoderHighThenTriggerLow,
    SelfUnsubscribeInDownstreamHighCallback,
    RaiseDecoderHighAndLocalReplyInDecodeHeaders,
    StopAllAndWatermarkOnEncodeHeaders,
    ResetStreamOnDemand,
  };
  Mode mode ABSL_GUARDED_BY(mutex){Mode::ObserveOnly};
  std::string target_path ABSL_GUARDED_BY(mutex);

  Event::Dispatcher* active_dispatcher ABSL_GUARDED_BY(mutex){nullptr};
  std::weak_ptr<std::atomic<bool>> active_alive ABSL_GUARDED_BY(mutex);
  std::function<void()> action_fn ABSL_GUARDED_BY(mutex);
  bool action_completed ABSL_GUARDED_BY(mutex){false};

  bool waitForCount(int BidirectionalWatermarkCounts::* field, int min_count) {
    absl::MutexLock lock(mutex);
    auto cond = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex) { return this->*field >= min_count; };
    return mutex.AwaitWithTimeout(absl::Condition(&cond),
                                  absl::FromChrono(TestUtility::DefaultTimeout));
  }

  // Expects a stat, which counts the downstream high watermarks the upstream filter chain was
  // called for, to agree with downstream_high. The worker keeps raising and lowering the watermark
  // while the stat and the count are read, so they are not read at one moment. For each event this
  // observer, which is before UpstreamCodecFilter in the chain, is called first, and then
  // UpstreamCodecFilter increments the stat, so the count leads the stat by at most the event which
  // is being delivered: the stat is not more than the count after it, and not more than one less
  // than the count before it. A double count would be as far off as the count itself.
  void expectStatAsDownstreamHigh(const std::function<uint64_t()>& read_stat) {
    uint64_t before, after;
    {
      absl::MutexLock lock(mutex);
      before = static_cast<uint64_t>(downstream_high);
    }
    const uint64_t stat = read_stat();
    {
      absl::MutexLock lock(mutex);
      after = static_cast<uint64_t>(downstream_high);
    }
    EXPECT_GE(stat + 1, before);
    EXPECT_LE(stat, after);
  }

  void runActiveAction() {
    Event::Dispatcher* disp = nullptr;
    std::weak_ptr<std::atomic<bool>> alive;
    std::function<void()> fn;
    {
      absl::MutexLock lock(mutex);
      disp = active_dispatcher;
      alive = active_alive;
      fn = action_fn;
      action_completed = false;
    }
    ASSERT_NE(disp, nullptr);
    disp->post([this, alive = std::move(alive), fn = std::move(fn)]() {
      if (auto guard = alive.lock(); guard != nullptr && guard->load()) {
        fn();
      }
      absl::MutexLock lock(mutex);
      action_completed = true;
    });
    absl::MutexLock lock(mutex);
    auto cond = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex) { return action_completed; };
    ASSERT_TRUE(mutex.AwaitWithTimeout(absl::Condition(&cond),
                                       absl::FromChrono(TestUtility::DefaultTimeout)));
  }
};

// Upstream HTTP filter that subscribes to both upstream (request-direction) and downstream
// (response-direction) watermark callbacks and optionally triggers edge-case watermark behaviors.
class BidirectionalWatermarkObserverFilter : public Http::PassThroughFilter {
public:
  explicit BidirectionalWatermarkObserverFilter(std::shared_ptr<BidirectionalWatermarkCounts> state)
      : state_(std::move(state)), alive_(std::make_shared<std::atomic<bool>>(true)),
        upstream_cb_(*this), downstream_cb_(*this) {}

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers, bool) override {
    BidirectionalWatermarkCounts::Mode mode;
    std::string target_path;
    {
      absl::MutexLock lock(state_->mutex);
      mode = state_->mode;
      target_path = state_->target_path;
    }
    if (!target_path.empty() && headers.getPathValue() != target_path) {
      is_target_stream_ = false;
      return Http::FilterHeadersStatus::Continue;
    }
    is_target_stream_ = true;
    if (mode == BidirectionalWatermarkCounts::Mode::PrePoolEncoderHighThenTriggerLow) {
      encoder_callbacks_->onEncoderFilterAboveWriteBufferHighWatermark();
      absl::MutexLock lock(state_->mutex);
      state_->active_dispatcher = &decoder_callbacks_->dispatcher();
      state_->active_alive = alive_;
      state_->action_fn = [this]() {
        encoder_callbacks_->onEncoderFilterBelowWriteBufferLowWatermark();
      };
    } else if (mode ==
               BidirectionalWatermarkCounts::Mode::RaiseDecoderHighAndLocalReplyInDecodeHeaders) {
      decoder_callbacks_->onDecoderFilterAboveWriteBufferHighWatermark();
      decoder_callbacks_->sendLocalReply(Http::Code::Forbidden, "blocked", nullptr, std::nullopt,
                                         "watermark_test_local_reply");
      return Http::FilterHeadersStatus::StopIteration;
    } else if (mode == BidirectionalWatermarkCounts::Mode::ResetStreamOnDemand) {
      absl::MutexLock lock(state_->mutex);
      state_->active_dispatcher = &decoder_callbacks_->dispatcher();
      state_->active_alive = alive_;
      state_->action_fn = [this]() { decoder_callbacks_->resetStream(); };
    }
    return Http::FilterHeadersStatus::Continue;
  }
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    decoder_callbacks_ = &callbacks;
    decoder_callbacks_->addUpstreamWatermarkCallbacks(upstream_cb_);
    upstream_subscribed_ = true;
    decoder_callbacks_->addDownstreamWatermarkCallbacks(downstream_cb_);
    downstream_subscribed_ = true;
  }

  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap&, bool) override {
    BidirectionalWatermarkCounts::Mode mode;
    {
      absl::MutexLock lock(state_->mutex);
      mode = state_->mode;
    }
    if (is_target_stream_ &&
        mode == BidirectionalWatermarkCounts::Mode::StopAllAndWatermarkOnEncodeHeaders &&
        !stopped_encode_headers_) {
      stopped_encode_headers_ = true;
      continue_cb_ = encoder_callbacks_->dispatcher().createSchedulableCallback([this]() {
        if (!alive_->load()) {
          return;
        }
        {
          absl::MutexLock lock(state_->mutex);
          ++state_->encoder_continued;
        }
        encoder_callbacks_->continueEncoding();
      });
      return Http::FilterHeadersStatus::StopAllIterationAndWatermark;
    }
    return Http::FilterHeadersStatus::Continue;
  }

  void onDestroy() override {
    alive_->store(false);
    if (continue_cb_ != nullptr) {
      continue_cb_->cancel();
    }
    if (decoder_callbacks_ != nullptr) {
      if (upstream_subscribed_) {
        decoder_callbacks_->removeUpstreamWatermarkCallbacks(upstream_cb_);
        upstream_subscribed_ = false;
      }
      if (downstream_subscribed_) {
        decoder_callbacks_->removeDownstreamWatermarkCallbacks(downstream_cb_);
        downstream_subscribed_ = false;
      }
    }
  }

private:
  class UpstreamSubscriber : public Http::UpstreamWatermarkCallbacks {
  public:
    explicit UpstreamSubscriber(BidirectionalWatermarkObserverFilter& parent) : parent_(parent) {}
    void onAboveWriteBufferHighWatermark() override {
      absl::MutexLock lock(parent_.state_->mutex);
      ++parent_.state_->upstream_high;
    }
    void onBelowWriteBufferLowWatermark() override {
      absl::MutexLock lock(parent_.state_->mutex);
      ++parent_.state_->upstream_low;
    }
    BidirectionalWatermarkObserverFilter& parent_;
  };

  class DownstreamSubscriber : public Http::DownstreamWatermarkCallbacks {
  public:
    explicit DownstreamSubscriber(BidirectionalWatermarkObserverFilter& parent) : parent_(parent) {}
    void onAboveWriteBufferHighWatermark() override {
      BidirectionalWatermarkCounts::Mode mode;
      {
        absl::MutexLock lock(parent_.state_->mutex);
        ++parent_.state_->downstream_high;
        mode = parent_.state_->mode;
      }
      if (mode == BidirectionalWatermarkCounts::Mode::SelfUnsubscribeInDownstreamHighCallback &&
          parent_.is_target_stream_ && parent_.downstream_subscribed_) {
        parent_.downstream_subscribed_ = false;
        parent_.decoder_callbacks_->removeDownstreamWatermarkCallbacks(*this);
        return;
      }
      if (mode == BidirectionalWatermarkCounts::Mode::StopAllAndWatermarkOnEncodeHeaders &&
          parent_.stopped_encode_headers_ && !parent_.scheduled_continue_ &&
          parent_.continue_cb_ != nullptr) {
        parent_.scheduled_continue_ = true;
        parent_.continue_cb_->scheduleCallbackNextIteration();
      }
    }
    void onBelowWriteBufferLowWatermark() override {
      absl::MutexLock lock(parent_.state_->mutex);
      ++parent_.state_->downstream_low;
    }
    BidirectionalWatermarkObserverFilter& parent_;
  };

  std::shared_ptr<BidirectionalWatermarkCounts> state_;
  std::shared_ptr<std::atomic<bool>> alive_;
  Event::SchedulableCallbackPtr continue_cb_;
  UpstreamSubscriber upstream_cb_;
  DownstreamSubscriber downstream_cb_;
  bool is_target_stream_{true};
  bool upstream_subscribed_{false};
  bool downstream_subscribed_{false};
  bool stopped_encode_headers_{false};
  bool scheduled_continue_{false};
};

class BidirectionalWatermarkObserverFilterFactory
    : public Server::Configuration::UpstreamHttpFilterConfigFactory {
public:
  explicit BidirectionalWatermarkObserverFilterFactory(
      std::shared_ptr<BidirectionalWatermarkCounts> state)
      : state_(std::move(state)) {}

  absl::StatusOr<Http::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&, const std::string&,
                               Server::Configuration::UpstreamFactoryContext&) override {
    auto state = state_;
    return [state](Http::FilterChainFactoryCallbacks& callbacks) -> void {
      callbacks.addStreamFilter(std::make_shared<BidirectionalWatermarkObserverFilter>(state));
    };
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<
        test::integration::filters::BidirectionalWatermarkObserverFilterConfig>();
  }
  std::string name() const override { return "envoy.test.bidirectional_watermark_observer"; }

private:
  std::shared_ptr<BidirectionalWatermarkCounts> state_;
};

// Downstream HCM filter that raises DownstreamFilterManager's high watermark in decodeHeaders()
// (before Router::Filter receives response headers) and holds it until released by the test thread.
struct DownstreamWatermarkDriverState {
  absl::Mutex mutex;
  Event::Dispatcher* dispatcher ABSL_GUARDED_BY(mutex){nullptr};
  std::weak_ptr<std::atomic<bool>> alive ABSL_GUARDED_BY(mutex);
  std::function<void()> lower_fn ABSL_GUARDED_BY(mutex);
  bool lowered ABSL_GUARDED_BY(mutex){false};

  void releaseBackpressure() {
    Event::Dispatcher* disp = nullptr;
    std::weak_ptr<std::atomic<bool>> alive_ref;
    std::function<void()> fn;
    {
      absl::MutexLock lock(mutex);
      disp = dispatcher;
      alive_ref = alive;
      fn = lower_fn;
      lowered = false;
    }
    ASSERT_NE(disp, nullptr);
    disp->post([this, alive_ref = std::move(alive_ref), fn = std::move(fn)]() {
      if (auto guard = alive_ref.lock(); guard != nullptr && guard->load()) {
        fn();
      }
      absl::MutexLock lock(mutex);
      lowered = true;
    });
    absl::MutexLock lock(mutex);
    auto cond = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex) { return lowered; };
    ASSERT_TRUE(mutex.AwaitWithTimeout(absl::Condition(&cond),
                                       absl::FromChrono(TestUtility::DefaultTimeout)));
  }
};

class DownstreamPreResponseWatermarkFilter : public Http::PassThroughFilter {
public:
  explicit DownstreamPreResponseWatermarkFilter(
      std::shared_ptr<DownstreamWatermarkDriverState> state)
      : state_(std::move(state)), alive_(std::make_shared<std::atomic<bool>>(true)) {}

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    encoder_callbacks_->onEncoderFilterAboveWriteBufferHighWatermark();
    raised_ = true;
    absl::MutexLock lock(state_->mutex);
    state_->dispatcher = &decoder_callbacks_->dispatcher();
    state_->alive = alive_;
    state_->lower_fn = [this]() {
      if (raised_) {
        raised_ = false;
        encoder_callbacks_->onEncoderFilterBelowWriteBufferLowWatermark();
      }
    };
    return Http::FilterHeadersStatus::Continue;
  }
  void onDestroy() override { alive_->store(false); }

private:
  std::shared_ptr<DownstreamWatermarkDriverState> state_;
  std::shared_ptr<std::atomic<bool>> alive_;
  bool raised_{false};
};

class DownstreamPreResponseWatermarkFilterFactory
    : public Server::Configuration::NamedHttpFilterConfigFactory {
public:
  explicit DownstreamPreResponseWatermarkFilterFactory(
      std::shared_ptr<DownstreamWatermarkDriverState> state)
      : state_(std::move(state)) {}

  absl::StatusOr<Http::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&, const std::string&,
                               Server::Configuration::FactoryContext&) override {
    auto state = state_;
    return [state](Http::FilterChainFactoryCallbacks& callbacks) -> void {
      callbacks.addStreamFilter(std::make_shared<DownstreamPreResponseWatermarkFilter>(state));
    };
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<
        test::integration::filters::BidirectionalWatermarkObserverFilterConfig>();
  }
  std::string name() const override { return "envoy.test.downstream_preresponse_watermark"; }

private:
  std::shared_ptr<DownstreamWatermarkDriverState> state_;
};

} // namespace

// Verifies that an upstream HTTP filter receives real backpressure in both directions:
// - slow upstream backend triggers UpstreamWatermarkCallbacks high/low;
// - slow downstream client triggers DownstreamWatermarkCallbacks high/low without double
//   counting upstream_flow_control_paused_reading_total.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, BidirectionalWatermarkPropagation) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);

  config_helper_.setBufferLimits(1024, 1024);
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl post_headers{
      {":method", "POST"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  auto encoder_decoder = codec_client_->startRequest(post_headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());

  // 1. Request direction: pause upstream reads and push > buffer limit from client.
  upstream_request_->readDisable(true);
  const std::string large_request(1024 * 1024, 'a');
  codec_client_->sendData(*request_encoder_, large_request, true);
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::upstream_high, 1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_backed_up_total", Ge(1));

  // Resume upstream reads and verify request drains and completes.
  upstream_request_->readDisable(false);
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ(large_request, upstream_request_->body().toString());
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::upstream_low, 1));

  // 2. Response direction: pause downstream client reads and push > buffer limit from backend.
  request_encoder_->getStream().readDisable(true);
  const std::string large_response(1024 * 1024, 'b');
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData(large_response, false);
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_paused_reading_total",
                               Ge(1));
  // Downstream watermark must not double-increment paused_reading_total vs subscriber delivery.
  counts->expectStatAsDownstreamHigh([&]() {
    return test_server_->counter("cluster.cluster_0.upstream_flow_control_paused_reading_total")
        ->value();
  });

  // Resume downstream client reads, send terminal frame, and verify response completes.
  request_encoder_->getStream().readDisable(false);
  ASSERT_TRUE(response->waitForWithDispatcherRun(
      [&]() {
        absl::MutexLock lock(counts->mutex);
        return counts->downstream_low >= 1;
      },
      "downstream low watermark", TestUtility::DefaultTimeout));
  upstream_request_->encodeData("end", true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ(large_response + "end", response->body());

  cleanupUpstreamAndDownstream();
}

// Verifies simultaneous full-duplex backpressure (slow backend + slow client on the same stream).
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       BidirectionalWatermarkFullDuplexSlowClientAndBackend) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);

  config_helper_.setBufferLimits(1024, 1024);
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl post_headers{
      {":method", "POST"}, {":path", "/duplex"}, {":scheme", "http"}, {":authority", "host"}};
  auto encoder_decoder = codec_client_->startRequest(post_headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());

  upstream_request_->readDisable(true);
  request_encoder_->getStream().readDisable(true);
  const std::string req_body(512 * 1024, 'r');
  const std::string resp_body(512 * 1024, 's');
  codec_client_->sendData(*request_encoder_, req_body, false);
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData(resp_body, false);

  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::upstream_high, 1));
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));

  upstream_request_->readDisable(false);
  request_encoder_->getStream().readDisable(false);
  ASSERT_TRUE(response->waitForWithDispatcherRun(
      [&]() {
        absl::MutexLock lock(counts->mutex);
        return counts->upstream_low >= 1 && counts->downstream_low >= 1;
      },
      "upstream and downstream low watermarks", TestUtility::DefaultTimeout));

  codec_client_->sendData(*request_encoder_, "req-end", true);
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ(req_body + "req-end", upstream_request_->body().toString());

  upstream_request_->encodeData("resp-end", true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ(resp_body + "resp-end", response->body());

  {
    absl::MutexLock lock(counts->mutex);
    EXPECT_EQ(counts->upstream_high, counts->upstream_low);
    EXPECT_EQ(counts->downstream_high, counts->downstream_low);
  }
  cleanupUpstreamAndDownstream();
}

// Verifies that a deferred downstream watermark flushes once on 100 Continue.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest, DeferredDownstreamWatermarkWith100Continue) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);
  auto ds_state = std::make_shared<DownstreamWatermarkDriverState>();
  DownstreamPreResponseWatermarkFilterFactory ds_factory(ds_state);
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> ds_registration(
      ds_factory);

  config_helper_.setBufferLimits(1024, 1024);
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) { hcm.set_proxy_100_continue(true); });
  config_helper_.prependFilter(R"EOF(
name: envoy.test.downstream_preresponse_watermark
typed_config:
  "@type": type.googleapis.com/test.integration.filters.BidirectionalWatermarkObserverFilterConfig
)EOF");
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {":path", "/100"},
                                         {":scheme", "http"},
                                         {":authority", "host"},
                                         {"expect", "100-continue"}};
  auto enc_dec = codec_client_->startRequest(headers);
  auto response = std::move(enc_dec.second);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());

  {
    absl::MutexLock lock(counts->mutex);
    EXPECT_EQ(counts->downstream_high, 0);
  }

  upstream_request_->encode1xxHeaders(Http::TestResponseHeaderMapImpl{{":status", "100"}});
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_paused_reading_total",
                               Ge(1));

  ds_state->releaseBackpressure();
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_low, 1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_resumed_reading_total",
                               Ge(1));

  codec_client_->sendData(enc_dec.first, "payload", true);
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData("ok", true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("ok", response->body());

  cleanupUpstreamAndDownstream();
}

// Verifies that a retriable 503 response does not flush deferred downstream watermarks or charge
// upstream_flow_control_paused_reading_total on the retried attempt.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       DeferredDownstreamWatermarkNotFlushedOnRetriable503) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);
  auto ds_state = std::make_shared<DownstreamWatermarkDriverState>();
  DownstreamPreResponseWatermarkFilterFactory ds_factory(ds_state);
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> ds_registration(
      ds_factory);

  config_helper_.setBufferLimits(1024, 1024);
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* retry_policy = hcm.mutable_route_config()
                                 ->mutable_virtual_hosts(0)
                                 ->mutable_routes(0)
                                 ->mutable_route()
                                 ->mutable_retry_policy();
        retry_policy->set_retry_on("5xx");
        retry_policy->mutable_num_retries()->set_value(1);
      });
  config_helper_.prependFilter(R"EOF(
name: envoy.test.downstream_preresponse_watermark
typed_config:
  "@type": type.googleapis.com/test.integration.filters.BidirectionalWatermarkObserverFilterConfig
)EOF");
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  FakeStreamPtr attempt1;
  FakeStreamPtr attempt2;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, attempt1));
  ASSERT_TRUE(attempt1->waitForEndStream(*dispatcher_));

  const uint64_t paused_before_503 =
      test_server_->counter("cluster.cluster_0.upstream_flow_control_paused_reading_total")
          ->value();
  attempt1->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, attempt2));
  ASSERT_TRUE(attempt2->waitForEndStream(*dispatcher_));

  const uint64_t paused_after_503 =
      test_server_->counter("cluster.cluster_0.upstream_flow_control_paused_reading_total")
          ->value();
  int downstream_high_after_503 = 0;
  {
    absl::MutexLock lock(counts->mutex);
    downstream_high_after_503 = counts->downstream_high;
  }

  // Attempt #2 succeeds and commits the response (flushing deferred watermark once).
  attempt2->encodeHeaders(default_response_headers_, false);
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));
  ds_state->releaseBackpressure();
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_low, 1));
  attempt2->encodeData("retry-ok", true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("retry-ok", response->body());

  EXPECT_EQ(paused_after_503, paused_before_503);
  EXPECT_EQ(downstream_high_after_503, 0);

  cleanupUpstreamAndDownstream();
}

// Verifies that deferred downstream watermarks compose cleanly with an upstream encoder filter
// returning StopAllIterationAndWatermark and buffering over the buffer limit.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       DeferredDownstreamWatermarkWithUpstreamEncoderStopAllAndWatermark) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  {
    absl::MutexLock lock(counts->mutex);
    counts->mode = BidirectionalWatermarkCounts::Mode::StopAllAndWatermarkOnEncodeHeaders;
  }
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);
  auto ds_state = std::make_shared<DownstreamWatermarkDriverState>();
  DownstreamPreResponseWatermarkFilterFactory ds_factory(ds_state);
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> ds_registration(
      ds_factory);

  config_helper_.setBufferLimits(1024, 1024);
  config_helper_.prependFilter(R"EOF(
name: envoy.test.downstream_preresponse_watermark
typed_config:
  "@type": type.googleapis.com/test.integration.filters.BidirectionalWatermarkObserverFilterConfig
)EOF");
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  const std::string body(64 * 1024, 'm');
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData(body, false);

  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::encoder_continued, 1));
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 2));

  ds_state->releaseBackpressure();
  ASSERT_TRUE(response->waitForWithDispatcherRun(
      [&]() {
        absl::MutexLock lock(counts->mutex);
        return counts->downstream_low >= 2;
      },
      "downstream low watermarks", TestUtility::DefaultTimeout));

  upstream_request_->encodeData("tail", true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(body + "tail", response->body());

  cleanupUpstreamAndDownstream();
}

// Verifies that lowering a pre-pool encoder high watermark does not steal an active downstream
// readDisable(true) and prematurely resume upstream reading while downstream is paused.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       PrePoolEncoderHighWatermarkNotStolenByDownstreamBackpressure) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  {
    absl::MutexLock lock(counts->mutex);
    counts->mode = BidirectionalWatermarkCounts::Mode::PrePoolEncoderHighThenTriggerLow;
  }
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);
  auto ds_state = std::make_shared<DownstreamWatermarkDriverState>();
  DownstreamPreResponseWatermarkFilterFactory ds_factory(ds_state);
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> ds_registration(
      ds_factory);

  config_helper_.setBufferLimits(1024, 1024);
  config_helper_.prependFilter(R"EOF(
name: envoy.test.downstream_preresponse_watermark
typed_config:
  "@type": type.googleapis.com/test.integration.filters.BidirectionalWatermarkObserverFilterConfig
)EOF");
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Committing response headers flushes the deterministic downstream high watermark (paused == 1).
  upstream_request_->encodeHeaders(default_response_headers_, false);
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_paused_reading_total",
                               Eq(1));
  EXPECT_EQ(0U,
            test_server_->counter("cluster.cluster_0.upstream_flow_control_resumed_reading_total")
                ->value());

  // Lowering the pre-pool encoder watermark must NOT steal downstream's readDisable(true).
  counts->runActiveAction();
  EXPECT_EQ(0U,
            test_server_->counter("cluster.cluster_0.upstream_flow_control_resumed_reading_total")
                ->value());

  // Releasing downstream backpressure resumes upstream reading once and completes the response.
  ds_state->releaseBackpressure();
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_resumed_reading_total",
                               Eq(1));
  upstream_request_->encodeData("end", true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("end", response->body());
  cleanupUpstreamAndDownstream();
}

// Verifies that an upstream filter unsubscribing itself inside DownstreamWatermarkCallbacks does
// not invalidate FilterManager iteration or cause heap-use-after-free.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       SelfUnsubscribeInDownstreamWatermarkCallbackDoesNotUaf) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  {
    absl::MutexLock lock(counts->mutex);
    counts->mode = BidirectionalWatermarkCounts::Mode::SelfUnsubscribeInDownstreamHighCallback;
  }
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);

  config_helper_.setBufferLimits(1024, 1024);
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(*request_encoder_, "", true);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  request_encoder_->getStream().readDisable(true);
  upstream_request_->encodeHeaders(default_response_headers_, false);
  const std::string body(512 * 1024, 'v');
  upstream_request_->encodeData(body, true);

  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));
  request_encoder_->getStream().readDisable(false);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(body, response->body());

  cleanupUpstreamAndDownstream();
}

// Verifies that local reply, client reset, backend reset, and filter reset while above high
// watermark all unwind cleanly without leaking watermarks on the shared HTTP/2 connection.
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       ResetAndLocalReplyWhileAboveHighWatermarkReuseH2Connection) {
  autonomous_upstream_ = false;
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  {
    absl::MutexLock lock(counts->mutex);
    counts->target_path = "/local-reply";
    counts->mode = BidirectionalWatermarkCounts::Mode::RaiseDecoderHighAndLocalReplyInDecodeHeaders;
  }
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);

  config_helper_.setBufferLimits(1024, 1024);
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // 1. Pre-pool filter raises decoder high watermark and sends 403 local reply.
  {
    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {":path", "/local-reply"},
                                           {":scheme", "http"},
                                           {":authority", "host"}};
    auto resp = codec_client_->makeRequestWithBody(headers, std::string(16 * 1024, 'a'));
    ASSERT_TRUE(resp->waitForEndStream());
    EXPECT_EQ("403", resp->headers().getStatusValue());
  }

  // 2. Client resets stream while request direction is above high watermark.
  {
    Http::TestRequestHeaderMapImpl post_headers{
        {":method", "POST"}, {":path", "/client-rst"}, {":scheme", "http"}, {":authority", "host"}};
    auto enc_dec = codec_client_->startRequest(post_headers);
    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    FakeStreamPtr up;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, up));
    ASSERT_TRUE(up->waitForHeadersComplete());

    up->readDisable(true);
    codec_client_->sendData(enc_dec.first, std::string(512 * 1024, 'b'), false);
    test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_backed_up_total", Ge(1));

    codec_client_->sendReset(enc_dec.first);
    ASSERT_TRUE(up->waitForReset());
  }

  // 3. Backend resets stream while response direction is above high watermark.
  {
    Http::TestRequestHeaderMapImpl get_headers{
        {":method", "GET"}, {":path", "/backend-rst"}, {":scheme", "http"}, {":authority", "host"}};
    auto enc_dec = codec_client_->startRequest(get_headers);
    codec_client_->sendData(enc_dec.first, "", true);
    FakeStreamPtr up;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, up));
    ASSERT_TRUE(up->waitForEndStream(*dispatcher_));

    enc_dec.first.getStream().readDisable(true);
    up->encodeHeaders(default_response_headers_, false);
    up->encodeData(std::string(512 * 1024, 'c'), false);
    test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_paused_reading_total",
                                 Ge(1));

    up->encodeResetStream();
    ASSERT_TRUE(enc_dec.second->waitForReset());
  }

  // 4. Upstream filter resets stream while both directions are above high watermark.
  {
    {
      absl::MutexLock lock(counts->mutex);
      counts->mode = BidirectionalWatermarkCounts::Mode::ResetStreamOnDemand;
      counts->target_path = "/filter-rst";
      counts->upstream_high = 0;
      counts->downstream_high = 0;
    }
    Http::TestRequestHeaderMapImpl post_headers{
        {":method", "POST"}, {":path", "/filter-rst"}, {":scheme", "http"}, {":authority", "host"}};
    auto enc_dec = codec_client_->startRequest(post_headers);
    FakeStreamPtr up;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, up));
    ASSERT_TRUE(up->waitForHeadersComplete());

    up->readDisable(true);
    enc_dec.first.getStream().readDisable(true);
    codec_client_->sendData(enc_dec.first, std::string(512 * 1024, 'd'), false);
    up->encodeHeaders(default_response_headers_, false);
    up->encodeData(std::string(512 * 1024, 'e'), false);
    ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::upstream_high, 1));
    ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));

    counts->runActiveAction();
    ASSERT_TRUE(enc_dec.second->waitForReset());
    ASSERT_TRUE(up->waitForReset());
  }

  // 5. Follow-up request on the same HTTP/2 connections succeeds cleanly.
  {
    {
      absl::MutexLock lock(counts->mutex);
      counts->target_path = "/none";
    }
    Http::TestRequestHeaderMapImpl ok_headers{
        {":method", "GET"}, {":path", "/ok"}, {":scheme", "http"}, {":authority", "host"}};
    auto ok_resp = codec_client_->makeHeaderOnlyRequest(ok_headers);
    FakeStreamPtr up;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, up));
    ASSERT_TRUE(up->waitForEndStream(*dispatcher_));
    up->encodeHeaders(default_response_headers_, false);
    up->encodeData("ok", true);
    ASSERT_TRUE(ok_resp->waitForEndStream());
    EXPECT_EQ("200", ok_resp->headers().getStatusValue());
    EXPECT_EQ("ok", ok_resp->body());
  }

  cleanupUpstreamAndDownstream();
}

// Verifies bidirectional watermark propagation with an HTTP/1.1 upstream connection (where
// readDisable() acts at connection granularity rather than HTTP/2 stream granularity).
TEST_P(StaticRouterOrClusterFiltersIntegrationTest,
       BidirectionalWatermarkPropagationHttp1Upstream) {
  autonomous_upstream_ = false;
  setUpstreamProtocol(Http::CodecType::HTTP1);
  auto counts = std::make_shared<BidirectionalWatermarkCounts>();
  BidirectionalWatermarkObserverFilterFactory factory(counts);
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration(
      factory);

  config_helper_.setBufferLimits(1024, 1024);
  addStaticTypedConfigFilter(
      "envoy.test.bidirectional_watermark_observer",
      test::integration::filters::BidirectionalWatermarkObserverFilterConfig());
  addCodecFilter();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl post_headers{
      {":method", "POST"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  auto encoder_decoder = codec_client_->startRequest(post_headers);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());

  // 1. Request direction: pause the HTTP/1 upstream socket and pump chunks until TCP buffers fill
  // and Envoy raises the upstream write buffer high watermark.
  ASSERT_TRUE(fake_upstream_connection_->readDisable(true));
  const std::string chunk(256 * 1024, 'a');
  size_t total_sent = 0;
  bool upstream_high_seen = false;
  for (int i = 0; i < 256 && !upstream_high_seen; ++i) {
    codec_client_->sendData(*request_encoder_, chunk, false);
    total_sent += chunk.size();
    upstream_high_seen = response->waitForWithDispatcherRun(
        [&]() {
          absl::MutexLock lock(counts->mutex);
          return counts->upstream_high >= 1;
        },
        "upstream high watermark", std::chrono::milliseconds(50));
  }
  ASSERT_TRUE(upstream_high_seen);
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_backed_up_total", Ge(1));

  // Resume upstream reads and verify the full request drains and lowers the watermark.
  ASSERT_TRUE(fake_upstream_connection_->readDisable(false));
  codec_client_->sendData(*request_encoder_, "", true);
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ(total_sent, upstream_request_->bodyLength());
  ASSERT_TRUE(response->waitForWithDispatcherRun(
      [&]() {
        absl::MutexLock lock(counts->mutex);
        return counts->upstream_low >= 1;
      },
      "upstream low watermark", TestUtility::DefaultTimeout));

  // 2. Response direction: pause downstream HTTP/2 stream reads and send response data over HTTP/1.
  request_encoder_->getStream().readDisable(true);
  const std::string large_response(1024 * 1024, 'b');
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData(large_response, false);
  ASSERT_TRUE(counts->waitForCount(&BidirectionalWatermarkCounts::downstream_high, 1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_flow_control_paused_reading_total",
                               Ge(1));
  counts->expectStatAsDownstreamHigh([&]() {
    return test_server_->counter("cluster.cluster_0.upstream_flow_control_paused_reading_total")
        ->value();
  });

  request_encoder_->getStream().readDisable(false);
  ASSERT_TRUE(response->waitForWithDispatcherRun(
      [&]() {
        absl::MutexLock lock(counts->mutex);
        return counts->downstream_low >= 1;
      },
      "downstream low watermark", TestUtility::DefaultTimeout));
  upstream_request_->encodeData("end", true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(response->complete());
  EXPECT_EQ(large_response + "end", response->body());

  cleanupUpstreamAndDownstream();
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

} // namespace
} // namespace Envoy
