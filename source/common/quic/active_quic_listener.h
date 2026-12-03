#pragma once

#include "envoy/config/listener/v3/listener.pb.h"
#include "envoy/config/listener/v3/quic_config.pb.h"
#include "envoy/network/connection_handler.h"
#include "envoy/network/listener.h"
#include "envoy/network/socket.h"
#include "envoy/runtime/runtime.h"
#include "envoy/server/process_context.h"

#include "source/common/protobuf/utility.h"
#include "source/common/quic/envoy_quic_connection_debug_visitor_factory_interface.h"
#include "source/common/quic/envoy_quic_connection_id_generator_factory.h"
#include "source/common/quic/envoy_quic_dispatcher.h"
#include "source/common/quic/envoy_quic_proof_source_factory_interface.h"
#include "source/common/quic/envoy_quic_server_preferred_address_config_factory.h"
#include "source/common/runtime/runtime_protos.h"
#include "source/common/tls/cert_compression.h"
#include "source/server/active_udp_listener.h"

#include "quiche/quic/core/quic_packet_writer.h"
#include "quiche/quic/load_balancer/load_balancer_encoder.h"

namespace Envoy {
namespace Quic {

// QUIC specific UdpListenerCallbacks implementation which delegates incoming
// packets, write signals and listener errors to QuicDispatcher.
class ActiveQuicListener : public Envoy::Server::ActiveUdpListenerBase,
                           Logger::Loggable<Logger::Id::quic> {
public:
  // TODO(bencebeky): Tune this value.
  static constexpr size_t kNumSessionsToCreatePerLoop = 16;

  ActiveQuicListener(
      Runtime::Loader& runtime, uint32_t worker_index, uint32_t concurrency,
      Event::Dispatcher& dispatcher, Network::UdpConnectionHandler& parent,
      Network::SocketSharedPtr&& listen_socket, Network::ListenerConfig& listener_config,
      const quic::QuicConfig& quic_config, bool kernel_worker_routing,
      const envoy::config::core::v3::RuntimeFeatureFlag& enabled, QuicStatNames& quic_stat_names,
      uint32_t packets_to_read_to_connection_count_ratio,
      EnvoyQuicCryptoServerStreamFactoryInterface& crypto_server_stream_factory,
      EnvoyQuicProofSourceFactoryInterface& proof_source_factory,
      QuicConnectionIdGeneratorPtr&& cid_generator, QuicConnectionIdWorkerSelector worker_selector,
      EnvoyQuicConnectionDebugVisitorFactoryInterfaceOptRef debug_visitor_factory,
      const Extensions::TransportSockets::Tls::CertCompression::Algorithms& cert_compression,
      bool reject_new_connections = false, bool enable_session_idle_list = false);

  ~ActiveQuicListener() override;

  void onListenerShutdown();
  uint64_t eventLoopsWithBufferedChlosForTest() const {
    return event_loops_with_buffered_chlo_for_test_;
  }

  // Network::UdpListenerCallbacks
  void onReadReady() override;
  void onWriteReady(const Network::Socket& socket) override;
  void onReceiveError(Api::IoError::IoErrorCode /*error_code*/) override {
    // No-op. Quic can't do anything upon listener error.
  }
  Network::UdpPacketWriter& udpPacketWriter() override { return *udp_packet_writer_; }
  quic::QuicPacketWriter* quicPacketWriter() { return quic_packet_writer_; }
  void onDataWorker(Network::UdpRecvData&& data) override;
  uint32_t destination(const Network::UdpRecvData& data) const override;
  size_t numPacketsExpectedPerEventLoop() const override;
  const Network::IoHandle::UdpSaveCmsgConfig& udpSaveCmsgConfig() const override {
    return udp_save_cmsg_config_;
  }

  // ActiveListenerImplBase
  void pauseListening() override;
  void resumeListening() override;
  void shutdownListener(const Network::ExtraShutdownListenerOptions& options) override;
  void updateListenerConfig(Network::ListenerConfig& config) override;
  void onFilterChainDraining(
      const std::list<const Network::FilterChain*>& draining_filter_chains) override;
  void onFilterChainDrainStart(const std::list<const Network::FilterChain*>& draining_filter_chains,
                               Network::ConnectionDrainEvent drain_event) override;
  void onListenerDrainStart(Network::ConnectionDrainEvent drain_event) override;

  void onCloseIdleHttpConnections(bool is_saturated) override;

protected:
  Event::Dispatcher& dispatcher() { return dispatcher_; }

private:
  friend class ActiveQuicListenerPeer;

  void closeConnectionsWithFilterChain(const Network::FilterChain* filter_chain);

  uint8_t random_seed_[16];
  std::unique_ptr<quic::QuicCryptoServerConfig> crypto_config_;
  Event::Dispatcher& dispatcher_;
  quic::QuicVersionManager version_manager_;
  std::unique_ptr<EnvoyQuicDispatcher> quic_dispatcher_;
  const bool kernel_worker_routing_;
  std::optional<Runtime::FeatureFlag> enabled_;
  Network::UdpPacketWriter* udp_packet_writer_;
  quic::QuicPacketWriter* quic_packet_writer_{nullptr};

  // The number of runs of the event loop in which at least one CHLO was buffered.
  // TODO(ggreenway): Consider making this a published stat, or some variation of this information.
  uint64_t event_loops_with_buffered_chlo_for_test_{0};
  uint32_t packets_to_read_to_connection_count_ratio_;
  EnvoyQuicCryptoServerStreamFactoryInterface& crypto_server_stream_factory_;
  const QuicConnectionIdGeneratorPtr connection_id_generator_;
  const QuicConnectionIdWorkerSelector select_connection_id_worker_;
  // Latches envoy.reloadable_features.quic_reject_all at the beginning of each event loop.
  bool reject_all_{false};
  // During hot restart, an optional handler for packets that weren't for existing connections.
  OptRef<Network::NonDispatchedUdpPacketHandler> non_dispatched_udp_packet_handler_;
  Network::IoHandle::UdpSaveCmsgConfig udp_save_cmsg_config_;
  // Maximum number of QUIC sessions to create per event loop.
  // This is an equivalent of max_connections_to_accept_per_socket_event for TCP
  // listeners.
  uint32_t max_sessions_per_event_loop_;
};

using ActiveQuicListenerPtr = std::unique_ptr<ActiveQuicListener>;

// A factory to create ActiveQuicListener based on given config.
class ActiveQuicListenerFactory : public Network::ActiveUdpListenerFactory,
                                  Logger::Loggable<Logger::Id::quic> {
public:
  ActiveQuicListenerFactory(
      const envoy::config::listener::v3::QuicProtocolOptions& config, uint32_t concurrency,
      QuicStatNames& quic_stat_names, ProtobufMessage::ValidationVisitor& validation_visitor,
      Server::Configuration::ListenerFactoryContext& context,
      const Extensions::TransportSockets::Tls::CertCompression::Algorithms& cert_compression,
      absl::Status& creation_status);

  // Network::ActiveUdpListenerFactory.
  Network::ConnectionHandler::ActiveUdpListenerPtr
  createActiveUdpListener(Runtime::Loader& runtime, uint32_t worker_index,
                          Network::UdpConnectionHandler& parent,
                          Network::SocketSharedPtr&& listen_socket_ptr,
                          Event::Dispatcher& dispatcher, Network::ListenerConfig& config) override;
  bool isTransportConnectionless() const override { return false; }
  const Network::Socket::OptionsSharedPtr& socketOptions() const override { return options_; }
  bool hasStatefulPacketRouting() const override { return has_stateful_packet_routing_; }
  absl::Status initializeCidGeneratorAndWorkerRouting();
  absl::Status initializeWorkerRouting(
      absl::Span<const Network::ListenSocketFactoryPtr> socket_factories) override;

  static void setDisableKernelBpfPacketRoutingForTest(bool val) {
    disable_kernel_bpf_packet_routing_for_test_ = val;
  }

  static absl::StatusOr<Extensions::TransportSockets::Tls::CertCompression::Algorithms>
  certCompressionForListener(const envoy::config::listener::v3::Listener& config,
                             ProtobufMessage::ValidationVisitor& validation_visitor);

  const Extensions::TransportSockets::Tls::CertCompression::Algorithms& certCompression() const {
    return cert_compression_;
  }

protected:
  const Extensions::TransportSockets::Tls::CertCompression::Algorithms cert_compression_;

  virtual Network::ConnectionHandler::ActiveUdpListenerPtr createActiveQuicListener(
      Runtime::Loader& runtime, uint32_t worker_index, uint32_t concurrency,
      Event::Dispatcher& dispatcher, Network::UdpConnectionHandler& parent,
      Network::SocketSharedPtr&& listen_socket, Network::ListenerConfig& listener_config,
      const quic::QuicConfig& quic_config, bool kernel_worker_routing,
      const envoy::config::core::v3::RuntimeFeatureFlag& enabled, QuicStatNames& quic_stat_names,
      uint32_t packets_to_read_to_connection_count_ratio,
      EnvoyQuicCryptoServerStreamFactoryInterface& crypto_server_stream_factory,
      EnvoyQuicProofSourceFactoryInterface& proof_source_factory,
      QuicConnectionIdGeneratorPtr&& cid_generator);

private:
  friend class ActiveQuicListenerFactoryPeer;

  struct WorkerRouting {
    EnvoyQuicConnectionIdGeneratorFactoryPtr cid_generator_factory_;
    QuicConnectionIdWorkerSelector worker_selector_;
    bool kernel_worker_routing_{};
  };

  absl::StatusOr<WorkerRouting>
  createWorkerRouting(EnvoyQuicConnectionIdGeneratorFactoryPtr cid_generator_factory,
                      Network::Socket::Options& options);
  const WorkerRouting& workerRouting(const Network::Address::Instance& listen_address) const;

  OptRef<EnvoyQuicCryptoServerStreamFactoryInterface> crypto_server_stream_factory_;
  OptRef<EnvoyQuicProofSourceFactoryInterface> proof_source_factory_;
  EnvoyQuicConnectionDebugVisitorFactoryInterfacePtr connection_debug_visitor_factory_;
  envoy::config::core::v3::TypedExtensionConfig cid_generator_config_;
  WorkerRouting legacy_worker_routing_;
  // Keyed by the address of the reuseport group.
  absl::flat_hash_map<std::string, WorkerRouting> reuseport_group_worker_routing_;
  EnvoyQuicServerPreferredAddressConfigPtr server_preferred_address_config_;
  quic::QuicConfig quic_config_;
  const uint32_t concurrency_;
  envoy::config::core::v3::RuntimeFeatureFlag enabled_;
  QuicStatNames& quic_stat_names_;
  const uint32_t packets_to_read_to_connection_count_ratio_;
  const Network::Socket::OptionsSharedPtr options_{std::make_shared<Network::Socket::Options>()};
  Server::Configuration::ListenerFactoryContext& context_;
  bool reject_new_connections_{};
  bool has_stateful_packet_routing_{};

  static bool disable_kernel_bpf_packet_routing_for_test_;
};

} // namespace Quic
} // namespace Envoy
