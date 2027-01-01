#include "source/extensions/load_balancing_policies/common/orca_oob_manager.h"

#include "envoy/http/codes.h"
#include "envoy/upstream/upstream.h"

#include "source/common/buffer/zero_copy_input_stream_impl.h"
#include "source/common/common/macros.h"
#include "source/common/config/well_known_names.h"
#include "source/common/grpc/common.h"
#include "source/common/http/codec_client.h"
#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/network/utility.h"
#include "source/common/orca/orca_parser.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/upstream/host_utility.h"

#include "xds/service/orca/v3/orca.pb.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace Common {

namespace {
constexpr absl::string_view kOrcaOobStatsPrefix = "lb_orca_oob.";
constexpr uint64_t kOobBackoffBaseIntervalMs = 1000;
constexpr uint64_t kOobBackoffMaxIntervalMs = 30000;
constexpr absl::string_view kOrcaOobServiceFullName = "xds.service.orca.v3.OpenRcaService";
constexpr absl::string_view kStreamCoreMetricsMethod = "StreamCoreMetrics";
// Multiplier on config_.reporting_period used to size the per-session inactivity watchdog.
// 3x gives the server two missed reports of slack before we treat the stream as
// stalled and reconnect via handleTransientFailure.
constexpr uint64_t kInactivityWatchdogMultiplier = 3;

// Max allowed size of a single gRPC frame accepted on an OOB OrcaLoadReport stream.
constexpr uint32_t kMaxOrcaReportFrameBytes = 64 * 1024;

// OOB reporting is always gRPC over HTTP/2; shared by all managers.
const Network::TransportSocketOptionsConstSharedPtr& h2AlpnOptions() {
  CONSTRUCT_ON_FIRST_USE(
      Network::TransportSocketOptionsConstSharedPtr,
      std::make_shared<const Network::TransportSocketOptionsImpl>(
          /*override_server_name=*/"",
          /*override_verify_san_list=*/std::vector<std::string>{},
          /*override_alpn=*/std::vector<std::string>{Http::Utility::AlpnNames::get().Http2}));
}

OrcaOobManagerConfig sanitizeConfig(OrcaOobManagerConfig config) {
  // Sessions jitter by random % period and arm watchdogs from it.
  if (config.reporting_period.count() <= 0) {
    config.reporting_period = std::chrono::milliseconds(kDefaultOobReportingPeriodMs);
  }
  return config;
}
} // namespace

void applyOrcaOobConnectionOverrides(
    const envoy::extensions::load_balancing_policies::common::v3::OrcaOobReportingConfig& proto,
    OrcaOobManagerConfig& config) {
  config.port_value = proto.port_value();
  config.authority = proto.authority();
  if (proto.has_transport_socket_match_criteria()) {
    auto metadata = std::make_shared<envoy::config::core::v3::Metadata>();
    (*metadata->mutable_filter_metadata())[Config::MetadataFilters::get()
                                               .ENVOY_TRANSPORT_SOCKET_MATCH] =
        proto.transport_socket_match_criteria();
    config.transport_socket_match_metadata = std::move(metadata);
  }
}

OrcaOobManager::OrcaOobManager(OrcaOobManagerConfig config,
                               const Upstream::PrioritySet& priority_set,
                               Event::Dispatcher& dispatcher, Random::RandomGenerator& random,
                               Stats::Scope& stats_scope)
    : dispatcher_(dispatcher), random_(random), config_(sanitizeConfig(std::move(config))),
      priority_set_(priority_set), oob_stats_(generateOrcaOobStats(stats_scope)) {}

OrcaOobManager::~OrcaOobManager() {
  const size_t session_count = oob_sessions_.size();
  for (auto& [host, session] : oob_sessions_) {
    session->disarm();
    dispatcher_.deferredDelete(std::move(session));
  }
  oob_sessions_.clear();
  oob_stats_.active_sessions_.sub(session_count);
}

absl::Status OrcaOobManager::initialize() {
  for (const auto& host_set : priority_set_.hostSetsPerPriority()) {
    onHostsAdded(host_set->hosts());
  }
  member_update_cb_ = priority_set_.addMemberUpdateCb(
      [this](const Upstream::HostVector& hosts_added,
             const Upstream::HostVector& hosts_removed) -> absl::Status {
        onHostsRemoved(hosts_removed);
        onHostsAdded(hosts_added);
        return absl::OkStatus();
      });
  return absl::OkStatus();
}

OrcaOobStats OrcaOobManager::generateOrcaOobStats(Stats::Scope& scope) {
  return {ALL_ORCA_OOB_STATS(POOL_COUNTER_PREFIX(scope, kOrcaOobStatsPrefix),
                             POOL_GAUGE_PREFIX(scope, kOrcaOobStatsPrefix))};
}

void OrcaOobManager::onHostsAdded(const Upstream::HostVector& hosts) {
  const size_t prior_size = oob_sessions_.size();
  for (const Upstream::HostSharedPtr& host : hosts) {
    auto [it, inserted] = oob_sessions_.try_emplace(host, nullptr);
    if (!inserted) {
      continue;
    }
    const uint64_t period_ms = config_.reporting_period.count();
    const std::chrono::milliseconds initial_delay(random_.random() % period_ms);
    it->second = std::make_unique<OobSession>(*this, host, initial_delay);
  }
  if (oob_sessions_.size() > prior_size) {
    oob_stats_.active_sessions_.add(oob_sessions_.size() - prior_size);
  }
}

void OrcaOobManager::onHostsRemoved(const Upstream::HostVector& hosts) {
  const size_t prior_size = oob_sessions_.size();
  for (const Upstream::HostSharedPtr& host : hosts) {
    auto it = oob_sessions_.find(host);
    if (it == oob_sessions_.end()) {
      continue;
    }
    it->second->disarm();
    dispatcher_.deferredDelete(std::move(it->second));
    oob_sessions_.erase(it);
  }
  if (oob_sessions_.size() < prior_size) {
    oob_stats_.active_sessions_.sub(prior_size - oob_sessions_.size());
  }
}

void OrcaOobManager::onSessionTerminated(OobSession* session) {
  auto it = oob_sessions_.find(session->host());
  ASSERT(it != oob_sessions_.end() && it->second.get() == session);
  dispatcher_.deferredDelete(std::move(it->second));
  oob_sessions_.erase(it);
  oob_stats_.active_sessions_.dec();
}

OrcaOobManager::OobSession::OobSession(OrcaOobManager& parent, Upstream::HostConstSharedPtr host,
                                       std::chrono::milliseconds initial_delay)
    : parent_(parent), host_(std::move(host)),
      backoff_(std::make_unique<JitteredExponentialBackOffStrategy>(
          kOobBackoffBaseIntervalMs, kOobBackoffMaxIntervalMs, parent_.random_)) {
  attempt_timer_ = parent_.dispatcher_.createTimer([this]() { connectAndStream(); });
  attempt_timer_->enableTimer(initial_delay);
  inactivity_timer_ =
      parent_.dispatcher_.createTimer([this]() { handleTransientFailure("inactivity timeout"); });
}

OrcaOobManager::OobSession::~OobSession() { ASSERT(codec_client_ == nullptr); }

void OrcaOobManager::OobSession::disarm() {
  attempt_timer_->disableTimer();
  inactivity_timer_->disableTimer();
  if (codec_client_ != nullptr) {
    tearDownCodec();
  }
}

void OrcaOobManager::OobSession::tearDownCodec() {
  ASSERT(codec_client_ != nullptr);
  expect_reset_ = true;
  auto client = std::move(codec_client_);
  client->close(Network::ConnectionCloseType::Abort);
  parent_.dispatcher_.deferredDelete(std::move(client));
  request_encoder_ = nullptr;
}

void OrcaOobManager::OobSession::decodeHeaders(Http::ResponseHeaderMapPtr&& headers,
                                               bool end_stream) {
  if (!Grpc::Common::isGrpcResponseHeaders(*headers, end_stream)) {
    const uint64_t http_status = Http::Utility::getResponseStatusOrNullopt(*headers).value_or(
        static_cast<uint64_t>(Http::Code::InternalServerError));
    const auto http_grpc_status = Grpc::Utility::httpToGrpcStatus(http_status);
    const auto status = end_stream
                            ? Grpc::Common::getGrpcStatus(*headers, /*allow_user_status=*/true)
                                  .value_or(http_grpc_status)
                            : http_grpc_status;
    onRpcComplete(status, "non-grpc response", end_stream);
    return;
  }
  if (end_stream) {
    const auto grpc_status = Grpc::Common::getGrpcStatus(*headers, /*allow_user_status=*/true);
    onRpcComplete(grpc_status.value_or(Grpc::Status::WellKnownGrpcStatus::Unknown), "trailers-only",
                  /*end_stream=*/true);
    return;
  }
}

void OrcaOobManager::OobSession::decodeData(Buffer::Instance& data, bool end_stream) {
  std::vector<Grpc::Frame> frames;
  if (!decoder_.decode(data, frames).ok()) {
    onRpcComplete(Grpc::Status::WellKnownGrpcStatus::Internal, "gRPC frame decode error",
                  end_stream);
    return;
  }
  for (auto& frame : frames) {
    if (frame.flags_ != Grpc::GRPC_FH_DEFAULT) {
      onRpcComplete(Grpc::Status::WellKnownGrpcStatus::Internal,
                    absl::StrCat("invalid frame flags=", static_cast<uint32_t>(frame.flags_)),
                    end_stream);
      return;
    }
    if (frame.length_ == 0) {
      continue;
    }
    xds::data::orca::v3::OrcaLoadReport report;
    Buffer::ZeroCopyInputStreamImpl stream(std::move(frame.data_));
    if (!report.ParseFromZeroCopyStream(&stream)) {
      onRpcComplete(Grpc::Status::WellKnownGrpcStatus::Internal, "invalid OrcaLoadReport payload",
                    end_stream);
      return;
    }
    onReport(report);
  }
  if (end_stream) {
    onRpcComplete(Grpc::Status::WellKnownGrpcStatus::Unknown,
                  "server ended stream without trailers", /*end_stream=*/true);
    return;
  }
  if (received_no_error_goaway_) {
    handleTransientFailure("graceful goaway, reconnecting");
  }
}

void OrcaOobManager::OobSession::decodeTrailers(Http::ResponseTrailerMapPtr&& trailers) {
  const auto status = Grpc::Common::getGrpcStatus(*trailers, /*allow_user_status=*/true);
  onRpcComplete(status.value_or(Grpc::Status::WellKnownGrpcStatus::Unknown),
                Grpc::Common::getGrpcMessage(*trailers),
                /*end_stream=*/true);
}

void OrcaOobManager::OobSession::onResetStream(Http::StreamResetReason reason, absl::string_view) {
  const bool expected_reset = expect_reset_;
  resetState();
  if (expected_reset) {
    return;
  }
  handleTransientFailure(
      absl::StrCat("stream reset: ", Http::Utility::resetReasonToString(reason)));
}

void OrcaOobManager::OobSession::onGoAway(Http::GoAwayErrorCode error_code) {
  if (error_code == Http::GoAwayErrorCode::NoError) {
    received_no_error_goaway_ = true;
    return;
  }
  handleTransientFailure(absl::StrCat("goaway error code=", static_cast<uint32_t>(error_code)));
}

void OrcaOobManager::OobSession::connectAndStream() {
  ASSERT(codec_client_ == nullptr);
  resetState();

  // Hosts in a priority set always have a resolved address. Guard against a custom Host
  // implementation returning nullptr by falling back to the primary address.
  Network::Address::InstanceConstSharedPtr dial_address = host_->orcaReportingAddress();
  if (dial_address == nullptr) {
    dial_address = host_->address();
  }
  if (dial_address == nullptr) {
    IS_ENVOY_BUG("ORCA OOB host has no resolvable address");
    parent_.oob_stats_.stream_failures_.inc();
    attempt_timer_->enableTimer(std::chrono::milliseconds(backoff_->nextBackOffMs()));
    return;
  }
  if (parent_.config_.port_value != 0) {
    if (dial_address->ip() != nullptr) {
      dial_address =
          Network::Utility::getAddressWithPort(*dial_address, parent_.config_.port_value);
    } else {
      ENVOY_LOG_ONCE(warn,
                     "ORCA OOB port_value override ({}) ignored for host {} with non-IP address",
                     parent_.config_.port_value, dial_address->asString());
    }
  }

  // :scheme reflects the transport socket securing the OOB connection, which may
  // differ from the cluster default via transport_socket_match_criteria.
  const auto* match_metadata = parent_.config_.transport_socket_match_metadata.get();
  Network::UpstreamTransportSocketFactory& transport_socket_factory =
      match_metadata != nullptr
          ? host_->resolveTransportSocketFactory(dial_address, match_metadata, h2AlpnOptions())
          : host_->transportSocketFactory();
  const bool secure_transport = transport_socket_factory.implementsSecureTransport();

  Upstream::Host::CreateConnectionData connection_data = host_->createOrcaReportingConnection(
      parent_.dispatcher_, h2AlpnOptions(), transport_socket_factory, dial_address);
  codec_client_ = parent_.createCodecClient(connection_data);
  if (codec_client_ == nullptr) {
    parent_.oob_stats_.stream_failures_.inc();
    ENVOY_LOG(debug, "ORCA OOB transient failure for {}: createCodecClient returned null",
              host_->address()->asString());
    attempt_timer_->enableTimer(std::chrono::milliseconds(backoff_->nextBackOffMs()));
    return;
  }
  codec_client_->addConnectionCallbacks(connection_callback_impl_);
  codec_client_->setCodecConnectionCallbacks(*this);
  request_encoder_ = &codec_client_->newStream(*this);
  request_encoder_->getStream().addCallbacks(*this);

  auto headers_message = Grpc::Common::prepareHeaders(
      authority(*dial_address), kOrcaOobServiceFullName, kStreamCoreMetricsMethod, std::nullopt);
  headers_message->headers().setReferenceScheme(secure_transport
                                                    ? Http::Headers::get().SchemeValues.Https
                                                    : Http::Headers::get().SchemeValues.Http);

  const auto status =
      request_encoder_->encodeHeaders(headers_message->headers(), /*end_stream=*/false);
  if (!status.ok()) {
    handleTransientFailure(absl::StrCat("encodeHeaders failed: ", status.message()));
    return;
  }

  xds::service::orca::v3::OrcaLoadReportRequest request;
  *request.mutable_report_interval() =
      Protobuf::util::TimeUtil::MillisecondsToDuration(parent_.config_.reporting_period.count());

  request_encoder_->encodeData(*Grpc::Common::serializeToGrpcFrame(request), /*end_stream=*/true);

  inactivity_timer_->enableTimer(parent_.config_.reporting_period * kInactivityWatchdogMultiplier);
}
void OrcaOobManager::OobSession::onConnectionEvent(Network::ConnectionEvent event) {
  if (event == Network::ConnectionEvent::Connected ||
      event == Network::ConnectionEvent::ConnectedZeroRtt) {
    return;
  }
  if (codec_client_ != nullptr) {
    handleTransientFailure("connection closed");
  }
}

void OrcaOobManager::OobSession::handleTransientFailure(absl::string_view reason) {
  if (codec_client_ == nullptr) {
    return; // codec already torn down by another path.
  }
  parent_.oob_stats_.stream_failures_.inc();
  ENVOY_CONN_LOG(debug, "ORCA OOB transient failure for {}: {}", *codec_client_,
                 host_->address()->asString(), reason);
  inactivity_timer_->disableTimer();
  tearDownCodec();
  resetState();
  attempt_timer_->enableTimer(std::chrono::milliseconds(backoff_->nextBackOffMs()));
}

void OrcaOobManager::OobSession::handleTerminal(Grpc::Status::GrpcStatus status,
                                                absl::string_view reason) {
  if (codec_client_ == nullptr) {
    return; // codec already torn down by another path.
  }
  parent_.oob_stats_.stream_terminated_.inc();
  ENVOY_CONN_LOG(info, "ORCA OOB terminal for {}: status={} {}", *codec_client_,
                 host_->address()->asString(), static_cast<int>(status), reason);
  inactivity_timer_->disableTimer();
  tearDownCodec();
  attempt_timer_->disableTimer();
  parent_.onSessionTerminated(this);
}

void OrcaOobManager::OobSession::onRpcComplete(Grpc::Status::GrpcStatus status,
                                               absl::string_view message, bool end_stream) {
  if (!end_stream && request_encoder_ != nullptr) {
    expect_reset_ = true;
    request_encoder_->getStream().resetStream(Http::StreamResetReason::LocalReset);
  }
  if (status == Grpc::Status::WellKnownGrpcStatus::Unimplemented) {
    handleTerminal(status, message);
  } else {
    handleTransientFailure(
        absl::StrCat("rpc complete status=", static_cast<int>(status), " ", message));
  }
}

void OrcaOobManager::OobSession::onReport(const xds::data::orca::v3::OrcaLoadReport& report) {
  parent_.oob_stats_.reports_received_.inc();
  backoff_->reset();
  inactivity_timer_->enableTimer(parent_.config_.reporting_period * kInactivityWatchdogMultiplier);
  const absl::Status valid = Envoy::Orca::validateOrcaLoadReport(report);
  if (!valid.ok()) {
    parent_.oob_stats_.report_errors_.inc();
    ENVOY_LOG_PERIODIC(error, std::chrono::seconds(10), "Invalid OOB ORCA report: {} for host {}",
                       valid.message(), host_->address()->asString());
    return;
  }
  // Deliver to every ORCA-interested HostLbPolicyData (empty stream_info; OOB has no downstream
  // stream). No recipient, or any recipient rejecting, counts as a report error.
  bool had_recipient = false;
  bool apply_failed = false;
  Upstream::HostUtility::forEachOrcaLoadReportRecipient(
      *host_, [&](Upstream::HostLbPolicyData& data) {
        had_recipient = true;
        const absl::Status status = data.onOrcaLoadReport(report, std::nullopt);
        if (!status.ok()) {
          apply_failed = true;
          ENVOY_LOG_PERIODIC(error, std::chrono::seconds(10),
                             "OOB onOrcaLoadReport failed: {} for host {}", status.message(),
                             host_->address()->asString());
        }
      });
  if (!had_recipient || apply_failed) {
    parent_.oob_stats_.report_errors_.inc();
  }
}

void OrcaOobManager::OobSession::resetState() {
  expect_reset_ = false;
  request_encoder_ = nullptr;
  decoder_ = Grpc::Decoder();
  decoder_.setMaxFrameLength(kMaxOrcaReportFrameBytes);
  received_no_error_goaway_ = false;
}

std::string
OrcaOobManager::OobSession::authority(const Network::Address::Instance& dial_address) const {
  // Explicit policy-level authority wins over everything.
  if (!parent_.config_.authority.empty()) {
    return parent_.config_.authority;
  }
  if (!host_->hostname().empty()) {
    return std::string(host_->hostname());
  }
  // For IP addresses, use the full address string which includes brackets for IPv6 and the port.
  if (dial_address.ip() != nullptr) {
    return dial_address.asString();
  }
  // Terminal fallback for non-IP addresses (e.g., UDS, Pipe) avoids using a
  // socket path as :authority.
  return host_->cluster().name();
}

Http::CodecClientPtr
ProdOrcaOobManager::createCodecClient(Upstream::Host::CreateConnectionData& data) {
  return std::make_unique<Http::CodecClientProd>(
      Http::CodecType::HTTP2, std::move(data.connection_), data.host_description_, dispatcher_,
      random_, /*transport_socket_options=*/nullptr);
}

} // namespace Common
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
