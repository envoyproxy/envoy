#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/core/v3/socket_option.pb.h"

#include "source/common/protobuf/protobuf.h"

#include "absl/container/flat_hash_map.h"
#include <optional>
#include "library/cc/engine.h"
#include "library/cc/key_value_store.h"
#include "library/cc/string_accessor.h"
#include "library/common/engine_types.h"

#include "library/cc/engine_builder_types.h"

namespace Envoy {
namespace Platform {

// The C++ Engine builder creates a structured bootstrap proto and modifies it through parameters
// set through the EngineBuilder API calls to produce the Bootstrap config that the Engine is
// created from.
class EngineBuilder {
public:
  EngineBuilder();
  EngineBuilder(EngineBuilder&&) = default;
  virtual ~EngineBuilder() = default;
  static std::string nativeNameToConfig(absl::string_view name);

  EngineBuilder& setLogLevel(Logger::Levels log_level);
  EngineBuilder& setLogger(std::unique_ptr<EnvoyLogger> logger);
  EngineBuilder& enableLogger(bool logger_on);
  EngineBuilder& setEngineCallbacks(std::unique_ptr<EngineCallbacks> callbacks);
  EngineBuilder& setOnEngineRunning(absl::AnyInvocable<void()> closure);
  EngineBuilder& setOnEngineExit(absl::AnyInvocable<void()> closure);
  EngineBuilder& setEventTracker(std::unique_ptr<EnvoyEventTracker> event_tracker);
  EngineBuilder& addConnectTimeoutSeconds(int connect_timeout_seconds);
  EngineBuilder& addDnsRefreshSeconds(int dns_refresh_seconds);
  EngineBuilder& addDnsFailureRefreshSeconds(int base, int max);
  EngineBuilder& addDnsQueryTimeoutSeconds(int dns_query_timeout_seconds);
  EngineBuilder& setDisableDnsRefreshOnFailure(bool disable_dns_refresh_on_failure);
  EngineBuilder& setDisableDnsRefreshOnNetworkChange(bool disable_dns_refresh_on_network_change);
  EngineBuilder& addDnsMinRefreshSeconds(int dns_min_refresh_seconds);
  EngineBuilder& setDnsNumRetries(uint32_t dns_num_retries);
  EngineBuilder& setGetaddrinfoNumThreads(uint32_t num_threads);
  EngineBuilder& addMaxConnectionsPerHost(int max_connections_per_host);
  EngineBuilder& addH2ConnectionKeepaliveIdleIntervalMilliseconds(
      int h2_connection_keepalive_idle_interval_milliseconds);
  EngineBuilder&
  addH2ConnectionKeepaliveTimeoutSeconds(int h2_connection_keepalive_timeout_seconds);
  // Configures Envoy to use the PlatformBridge filter named `name`. An instance of
  // envoy_http_filter must be registered as a platform API with the same name.
  EngineBuilder& setAppVersion(std::string app_version);
  EngineBuilder& setAppId(std::string app_id);
  EngineBuilder& setDeviceOs(std::string app_id);
  EngineBuilder& setStreamIdleTimeoutSeconds(int stream_idle_timeout_seconds);
  EngineBuilder& setPerTryIdleTimeoutSeconds(int per_try_idle_timeout_seconds);
  EngineBuilder& setRequestTimeoutMilliseconds(int request_timeout_ms);
  // Sets the maximum number of request body bytes buffered per request for retries and internal
  // redirects. A request with a larger body is not retried, and fails with a 507 if it exceeds
  // the limit while a retry is pending. A limit above the stream buffer limit also raises the
  // buffer limit for every request. Defaults to 4096.
  EngineBuilder& setRequestBodyBufferLimitBytes(uint32_t request_body_buffer_limit_bytes);
  EngineBuilder& enableGzipDecompression(bool gzip_decompression_on);
  EngineBuilder& enableBrotliDecompression(bool brotli_decompression_on);
  EngineBuilder& enableSocketTagging(bool socket_tagging_on);
  EngineBuilder& enableHttp3(bool http3_on);
  // If true, all HTTP requests are handled on a dedicated worker thread instead of on the Envoy
  // main thread which also handles all xDS requests.
  // Note: Engine in worker thread model doesn't support platform certificate validation and system
  // proxy settings. And these settings will be ignored if worker thread model is enabled.
  EngineBuilder& enableWorkerThread(bool use_worker_thread);
  EngineBuilder& enableEarlyData(bool early_data_on);
  EngineBuilder& enableScone(bool enable);
  EngineBuilder& addQuicConnectionOption(std::string option);
  EngineBuilder& addQuicClientConnectionOption(std::string option);
  // Deprecated, use addQuicConnectionOption() instead.
  EngineBuilder& setHttp3ConnectionOptions(std::string options);
  // Deprecated, use addQuicClientConnectionOption() instead.
  EngineBuilder& setHttp3ClientConnectionOptions(std::string options);
  EngineBuilder& addQuicHint(std::string host, int port);
  EngineBuilder& addQuicCanonicalSuffix(std::string suffix);
  // 0 means port migration is disabled.
  EngineBuilder& setNumTimeoutsToTriggerPortMigration(int num_timeouts);
  EngineBuilder& enableInterfaceBinding(bool interface_binding_on);
  EngineBuilder& enableDrainPostDnsRefresh(bool drain_post_dns_refresh_on);
  EngineBuilder& setUdpSocketReceiveBufferSize(int32_t size);
  EngineBuilder& setUdpSocketSendBufferSize(int32_t size);
  EngineBuilder& enforceTrustChainVerification(bool trust_chain_verification_on);
  EngineBuilder& setUpstreamTlsSni(std::string sni);
  EngineBuilder& enablePlatformCertificatesValidation(bool platform_certificates_validation_on);
  EngineBuilder& setUseQuicPlatformPacketWriter(bool use_quic_platform_packet_writer);
  // If called to enable QUIC connection migration, no need to call setUseQuicPlatformPacketWriter()
  // separately.
  EngineBuilder& enableQuicConnectionMigration(bool quic_connection_migration_on);
  EngineBuilder& setMigrateIdleQuicConnection(bool migrate_idle_quic_connection);
  // 0 means using the Envoy default 30s.
  EngineBuilder& setMaxIdleTimeBeforeQuicMigrationSeconds(int max_idle_time_before_quic_migration);
  // 0 means using the Envoy default 128s.
  EngineBuilder& setMaxTimeOnNonDefaultNetworkSeconds(int max_time_on_non_default_network);

  EngineBuilder& enableDnsCache(bool dns_cache_on, int save_interval_seconds = 1);
  // Set additional socket options on the upstream cluster outbound sockets.
  EngineBuilder& setAdditionalSocketOptions(
      const std::vector<envoy::config::core::v3::SocketOption>& socket_options);
  // Adds the hostnames that should be pre-resolved by DNS prior to the first request issued for
  // that host. When invoked, any previous preresolve hostname entries get cleared and only the ones
  // provided in the hostnames argument get set.
  // TODO(abeyad): change this method and the other language APIs to take a {host,port} pair.
  // E.g. addDnsPreresolveHost(std::string host, uint32_t port);
  EngineBuilder& addDnsPreresolveHostnames(const std::vector<std::string>& hostnames);
  EngineBuilder&
  setDnsResolver(const envoy::config::core::v3::TypedExtensionConfig& dns_resolver_config);
  EngineBuilder& addNativeFilter(std::string name, std::string typed_config);
  EngineBuilder& addNativeFilter(const std::string& name, const Protobuf::Any& typed_config);

  EngineBuilder& addPlatformFilter(const std::string& name);
  // Adds a runtime guard for the `envoy.reloadable_features.<guard>`.
  // For example if the runtime guard is `envoy.reloadable_features.use_foo`, the guard name is
  // `use_foo`.
  EngineBuilder& addRuntimeGuard(std::string guard, bool value);
  // Adds a runtime guard for the `envoy.restart_features.<guard>`. Restart features cannot be
  // changed after the Envoy applicable has started and initialized.
  // For example if the runtime guard is `envoy.restart_features.use_foo`, the guard name is
  // `use_foo`.
  EngineBuilder& addRestartRuntimeGuard(std::string guard, bool value);

  // These functions don't affect the Bootstrap configuration but instead perform registrations.
  EngineBuilder& addKeyValueStore(std::string name, KeyValueStoreSharedPtr key_value_store);
  EngineBuilder& addStringAccessor(std::string name, StringAccessorSharedPtr accessor);

  // Sets the thread priority of the Envoy main (network) thread.
  // The value must be an integer between -20 (highest priority) and 19 (lowest priority). Values
  // outside of this range will be ignored.
  EngineBuilder& setNetworkThreadPriority(int thread_priority);
  // Sets the high watermark for the response buffer. The low watermark is set to half of this
  // value. Defaults to 2MB if not set.
  EngineBuilder& setBufferHighWatermark(size_t high_watermark);

  // Sets the QUIC connection idle timeout in seconds.
  EngineBuilder& setQuicConnectionIdleTimeoutSeconds(int quic_connection_idle_timeout_seconds);

  // Sets the QUIC connection keepalive initial interval in nanoseconds
  EngineBuilder& setKeepAliveInitialIntervalMilliseconds(int keepalive_initial_interval_ms);

  // Sets the maximum number of concurrent streams on a multiplexed connection (HTTP/2 or HTTP/3).
  EngineBuilder& setMaxConcurrentStreams(int max_concurrent_streams);

  // Sets the node.id field in the Bootstrap configuration.
  EngineBuilder& setNodeId(std::string node_id);
  // Sets the node.locality field in the Bootstrap configuration.
  EngineBuilder& setNodeLocality(std::string region, std::string zone, std::string sub_zone);
  // Sets the node.metadata field in the Bootstrap configuration.
  EngineBuilder& setNodeMetadata(Protobuf::Struct node_metadata);
  // Sets whether to collect Envoy's internal stats (counters & guages). Off by default.
  EngineBuilder& enableStatsCollection(bool stats_collection_on);
#if defined(__APPLE__)
  // If true, initialize the platform network change monitor to listen for network change events.
  // Only takes effect on iOS, where it is required in order to enable the network change monitor.
  // Defaults to false.
  EngineBuilder& enableNetworkChangeMonitor(bool network_change_monitor_on);
#endif

#ifdef ENVOY_MOBILE_XDS
  // Sets the xDS configuration for the Envoy Mobile engine.
  //
  // `xds_builder`: the XdsBuilder instance used to specify the xDS configuration options.
  EngineBuilder& setXds(XdsBuilder xds_builder);
#endif // ENVOY_MOBILE_XDS

#if defined(__APPLE__)
  // Right now, this API is only used by Apple (iOS) to register the Apple proxy resolver API for
  // use in reading and using the system proxy settings.
  // If/when we move Android system proxy registration to the C++ Engine Builder, we will make this
  // API available on all platforms.
  // The optional `refresh_interval_secs` parameter determines how often the system proxy settings
  // are polled by the operating system; defaults to 10 seconds. If the value is <= 0, the default
  // value will be used.
  EngineBuilder& respectSystemProxySettings(bool value, int refresh_interval_secs = 10);
  EngineBuilder& setIosNetworkServiceType(int ios_network_service_type);
#endif

  // This is separated from build() for the sake of testability
  virtual std::unique_ptr<envoy::config::bootstrap::v3::Bootstrap> generateBootstrap() const;

  EngineSharedPtr build();

private:
  struct NativeFilterConfig {
    NativeFilterConfig(std::string name, std::string typed_config)
        : name_(std::move(name)), textproto_typed_config_(std::move(typed_config)) {}

    NativeFilterConfig(const std::string& name, const Protobuf::Any& typed_config)
        : name_(name), typed_config_(typed_config) {}

    std::string name_;
    std::string textproto_typed_config_{};
    Protobuf::Any typed_config_{};
  };

  Logger::Levels log_level_ = Logger::Levels::info;
  std::unique_ptr<EnvoyLogger> logger_{nullptr};
  bool enable_logger_{true};
  std::unique_ptr<EngineCallbacks> callbacks_;
  std::unique_ptr<EnvoyEventTracker> event_tracker_{nullptr};

  int connect_timeout_seconds_ = 10;
  int dns_refresh_seconds_ = 60;
  int dns_failure_refresh_seconds_base_ = 2;
  int dns_failure_refresh_seconds_max_ = 10;
  int dns_query_timeout_seconds_ = 120;
  bool disable_dns_refresh_on_failure_{false};
  bool disable_dns_refresh_on_network_change_{false};
  std::optional<uint32_t> dns_num_retries_ = 3;
  uint32_t getaddrinfo_num_threads_ = 1;
  int h2_connection_keepalive_idle_interval_milliseconds_ = 100000000;
  int h2_connection_keepalive_timeout_seconds_ = 15;
  std::string app_version_ = "unspecified";
  std::string app_id_ = "unspecified";
  std::string device_os_ = "unspecified";
  int stream_idle_timeout_seconds_ = 15;
  int per_try_idle_timeout_seconds_ = 15;
  int request_timeout_ms_ = 0;
  uint32_t request_body_buffer_limit_bytes_ = 4096;
  bool gzip_decompression_filter_ = true;
  bool brotli_decompression_filter_ = false;
  bool socket_tagging_filter_ = false;
  bool platform_certificates_validation_on_ = false;
  bool dns_cache_on_ = false;
  int dns_cache_save_interval_seconds_ = 1;
  std::optional<int> network_thread_priority_ = std::nullopt;
  std::optional<size_t> high_watermark_ = std::nullopt;

  absl::flat_hash_map<std::string, KeyValueStoreSharedPtr> key_value_stores_{};

  bool enable_interface_binding_ = false;
  bool enable_drain_post_dns_refresh_ = false;
  bool enforce_trust_chain_verification_ = true;
  std::string upstream_tls_sni_;
  bool enable_http3_ = true;
  bool enable_early_data_{true};
  bool scone_enabled_ = false;
  std::string http3_connection_options_ = "";
  std::string http3_client_connection_options_ = "";
  // EVMB is to distinguish Envoy Mobile client connections.
  std::vector<std::string> quic_connection_options_{"AKDU", "BWRS", "5RTO", "EVMB"};
  std::vector<std::string> quic_client_connection_options_;
  std::vector<std::pair<std::string, int>> quic_hints_;
  std::vector<std::string> quic_suffixes_;
  int num_timeouts_to_trigger_port_migration_ = 0;
#if defined(__APPLE__)
  bool respect_system_proxy_settings_ = true;
  int proxy_settings_refresh_interval_secs_ = 10;
  int ios_network_service_type_ = 0;
#endif
  int dns_min_refresh_seconds_ = 60;
  int max_connections_per_host_ = 7;

  std::vector<NativeFilterConfig> native_filter_chain_;
  std::vector<std::pair<std::string /* host */, uint32_t /* port */>> dns_preresolve_hostnames_;
  std::optional<envoy::config::core::v3::TypedExtensionConfig> dns_resolver_config_;
  std::vector<envoy::config::core::v3::SocketOption> socket_options_;

  std::vector<std::pair<std::string, bool>> runtime_guards_;
  std::vector<std::pair<std::string, bool>> restart_runtime_guards_;
  absl::flat_hash_map<std::string, StringAccessorSharedPtr> string_accessors_;

  // This is the same value Cronet uses for QUIC:
  // https://source.chromium.org/chromium/chromium/src/+/main:net/quic/quic_context.h;drc=ccfe61524368c94b138ddf96ae8121d7eb7096cf;l=87
  int32_t udp_socket_receive_buffer_size_ = 1024 * 1024; // 1MB
  // This is the same value Cronet uses for QUIC:
  // https://source.chromium.org/chromium/chromium/src/+/main:net/quic/quic_session_pool.cc;l=790-793;drc=7f04a8e033c23dede6beae129cd212e6d4473d72
  // https://source.chromium.org/chromium/chromium/src/+/main:net/third_party/quiche/src/quiche/quic/core/quic_constants.h;l=43-47;drc=34ad7f3844f882baf3d31a6bc6e300acaa0e3fc8
  int32_t udp_socket_send_buffer_size_ = 1452 * 20;
  // These are the same values Cronet uses for QUIC:
  // https://source.chromium.org/chromium/chromium/src/+/main:net/quic/quic_context.cc;l=21-22;drc=6849bf6b37e96bd1c38a5f77f7deaa28b53779c4;bpv=1;bpt=1
  const uint32_t initial_stream_window_size_ = 6 * 1024 * 1024;      // 6MB
  const uint32_t initial_connection_window_size_ = 15 * 1024 * 1024; // 15MB
  int quic_connection_idle_timeout_seconds_ = 60;

  int keepalive_initial_interval_ms_ = 0;
  int max_concurrent_streams_ = 0;
  bool use_quic_platform_packet_writer_ = false;

  // QUIC connection migration.
  bool enable_quic_connection_migration_ = false;
  bool migrate_idle_quic_connection_ = false;
  int max_idle_time_before_quic_migration_seconds_ = 0;
  int max_time_on_non_default_network_seconds_ = 0;

  std::string node_id_;
  std::optional<NodeLocality> node_locality_ = std::nullopt;
  std::optional<Protobuf::Struct> node_metadata_ = std::nullopt;
  bool enable_stats_collection_ = true;
  bool use_worker_thread_{false};
  bool enable_network_change_monitor_{false};

#ifdef ENVOY_MOBILE_XDS
  std::optional<XdsBuilder> xds_builder_ = std::nullopt;
#endif // ENVOY_MOBILE_XDS
};

using EngineBuilderSharedPtr = std::shared_ptr<EngineBuilder>;

} // namespace Platform
} // namespace Envoy
