#include "source/extensions/upstreams/http/udp/upstream_request.h"

#include <cstdint>
#include <memory>

#include "envoy/upstream/upstream.h"

#include "source/common/common/assert.h"
#include "source/common/common/logger.h"
#include "source/common/common/utility.h"
#include "source/common/http/codes.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/headers.h"
#include "source/common/http/message_impl.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/router/router.h"
#include "source/common/upstream/udp_source_address_policy.h"
#include "source/extensions/common/proxy_protocol/proxy_protocol_header.h"

#include "quiche/common/masque/connect_udp_datagram_payload.h"
#include "quiche/common/simple_buffer_allocator.h"

namespace Envoy {
namespace Extensions {
namespace Upstreams {
namespace Http {
namespace Udp {

void UdpConnPool::newStream(Router::GenericConnectionPoolCallbacks* callbacks) {
  Envoy::Network::SocketPtr socket = createSocket(host_);
  auto source_address_selector = host_->cluster().getUpstreamLocalAddressSelector();
  const auto source_address_policy = Upstream::UdpSourceAddressPolicy::fromUpstreamLocalAddress(
      source_address_selector->getUpstreamLocalAddress(host_->address(), /*socket_options=*/nullptr,
                                                       /*transport_socket_options=*/{}));
  const auto socket_setup_result = source_address_policy.prepareSocket(*socket);
  if (!socket_setup_result.ok()) {
    using FailureReason = Upstream::UdpSourceAddressPolicy::SocketSetupResult::FailureReason;
    if (socket_setup_result.failure_reason_ == FailureReason::SocketOption) {
      callbacks->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                               "Failed to apply socket option for UDP upstream", host_);
    } else {
      ASSERT(socket_setup_result.failure_reason_ == FailureReason::Bind);
      callbacks->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                               "Failed to bind for UDP upstream", host_);
    }
    return;
  }

  const Network::ConnectionInfoProvider& connection_info_provider =
      socket->connectionInfoProvider();
  Router::UpstreamToDownstream& upstream_to_downstream = callbacks->upstreamToDownstream();
  ASSERT(upstream_to_downstream.connection().has_value());
  Event::Dispatcher& dispatcher = upstream_to_downstream.connection()->dispatcher();
  auto upstream =
      std::make_unique<UdpUpstream>(&upstream_to_downstream, std::move(socket), host_, dispatcher);
  StreamInfo::StreamInfoImpl stream_info(dispatcher.timeSource(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::Connection);

  callbacks->onPoolReady(std::move(upstream), host_, connection_info_provider, stream_info, {});
}

UdpUpstream::UdpUpstream(Router::UpstreamToDownstream* upstream_to_downstream,
                         Network::SocketPtr socket, Upstream::HostConstSharedPtr host,
                         Event::Dispatcher& dispatcher)
    : upstream_to_downstream_(upstream_to_downstream), socket_(std::move(socket)), host_(host),
      dispatcher_(dispatcher) {
  socket_->ioHandle().initializeFileEvent(
      dispatcher_,
      [this](uint32_t) {
        onSocketReadReady();
        return absl::OkStatus();
      },
      Event::PlatformDefaultTriggerType, Event::FileReadyType::Read);
}

void UdpUpstream::encodeData(Buffer::Instance& data, bool end_stream) {
  for (const Buffer::RawSlice& slice : data.getRawSlices()) {
    absl::string_view mem_slice(static_cast<const char*>(slice.mem_), slice.len_);
    if (!capsule_parser_.IngestCapsuleFragment(mem_slice)) {
      ENVOY_LOG_MISC(error, "Capsule ingestion error occurred: slice = {}", mem_slice);
      break;
    }
  }
  if (end_stream) {
    capsule_parser_.ErrorIfThereIsRemainingBufferedData();
  }
}

Envoy::Http::Status UdpUpstream::encodeHeaders(const Envoy::Http::RequestHeaderMap& /*headers*/,
                                               bool end_stream) {
  // For successful CONNECT-UDP handshakes, synthesizes the 200 response headers downstream.
  Envoy::Http::ResponseHeaderMapPtr response_headers{
      Envoy::Http::createHeaderMap<Envoy::Http::ResponseHeaderMapImpl>(
          {{Envoy::Http::Headers::get().Status, "200"},
           {Envoy::Http::Headers::get().CapsuleProtocol, "?1"}})};
  if (end_stream) {
    // If the request header is the end of the stream, responds with 400 Bad Request. Does not
    // return an error code to avoid replying with 503 Service Unavailable.
    response_headers->setStatus("400");
    response_headers->remove(Envoy::Http::Headers::get().CapsuleProtocol);
    upstream_to_downstream_->onResetStream(Envoy::Http::StreamResetReason::ConnectError, "");
  } else {
    Api::SysCallIntResult rc = socket_->connect(host_->address());
    if (SOCKET_FAILURE(rc.return_value_)) {
      return absl::InternalError("Upstream socket connect failure.");
    }
  }
  // Indicates the end of stream for the subsequent filters in the chain.
  upstream_to_downstream_->decodeHeaders(std::move(response_headers), end_stream);
  return Envoy::Http::okStatus();
}

void UdpUpstream::resetStream() {
  upstream_to_downstream_ = nullptr;
  socket_->close();
}

void UdpUpstream::onSocketReadReady() {
  uint32_t packets_dropped = 0;
  const Api::IoErrorPtr result = Network::Utility::readPacketsFromSocket(
      socket_->ioHandle(), *socket_->connectionInfoProvider().localAddress(), *this,
      dispatcher_.timeSource(), /*allow_gro=*/true, /*allow_mmsg=*/true, packets_dropped);

  // Delivering a packet downstream may reset the stream, which closes the socket and may destroy
  // this object, so the packets are only delivered after the socket read loop is done.
  std::vector<Buffer::InstancePtr> packets;
  packets.swap(received_packets_);
  const std::shared_ptr<bool> alive = alive_;
  for (Buffer::InstancePtr& packet : packets) {
    if (!*alive || upstream_to_downstream_ == nullptr) {
      return;
    }
    Buffer::OwnedImpl capsule_data;
    {
      // The serialized capsule references this object's allocator, so it must be released before
      // the data is delivered downstream.
      std::string data = packet->toString();
      quiche::ConnectUdpDatagramUdpPacketPayload payload(data);
      quiche::QuicheBuffer serialized_capsule = SerializeCapsule(
          quiche::Capsule::Datagram(payload.Serialize()), &capsule_buffer_allocator_);
      capsule_data.add(serialized_capsule.AsStringView());
    }
    bytes_meter_->addWireBytesReceived(capsule_data.length());
    upstream_to_downstream_->decodeData(capsule_data, /*end_stream=*/false);
  }
  if (!*alive || upstream_to_downstream_ == nullptr) {
    return;
  }
  // Reuses the allocated capacity for the next read event.
  packets.clear();
  received_packets_.swap(packets);
  if (result == nullptr) {
    socket_->ioHandle().activateFileEvents(Event::FileReadyType::Read);
  }
}

// The local and peer addresses are not used in this method since the socket is already bound and
// connected to the upstream server in the encodeHeaders method.
void UdpUpstream::processPacket(Network::Address::InstanceConstSharedPtr /*local_address*/,
                                Network::Address::InstanceConstSharedPtr /*peer_address*/,
                                Buffer::InstancePtr buffer, MonotonicTime /*receive_time*/,
                                uint8_t /*tos*/, Buffer::OwnedImpl /*saved_cmsg*/) {
  received_packets_.push_back(std::move(buffer));
}

bool UdpUpstream::OnCapsule(const quiche::Capsule& capsule) {
  quiche::CapsuleType capsule_type = capsule.capsule_type();
  if (capsule_type != quiche::CapsuleType::DATAGRAM) {
    // Silently drops capsules with an unknown type.
    return true;
  }

  std::unique_ptr<quiche::ConnectUdpDatagramPayload> connect_udp_datagram_payload =
      quiche::ConnectUdpDatagramPayload::Parse(capsule.datagram_capsule().http_datagram_payload);
  if (!connect_udp_datagram_payload) {
    // Indicates parsing failure to reset the data stream.
    return false;
  }

  if (connect_udp_datagram_payload->GetType() !=
      quiche::ConnectUdpDatagramPayload::Type::kUdpPacket) {
    // Silently drops Datagrams with an unknown Context ID.
    return true;
  }

  Buffer::InstancePtr buffer = std::make_unique<Buffer::OwnedImpl>();
  buffer->add(connect_udp_datagram_payload->GetUdpProxyingPayload());
  bytes_meter_->addWireBytesSent(buffer->length());
  Api::IoCallUint64Result rc = Network::Utility::writeToSocket(
      socket_->ioHandle(), *buffer, /*local_ip=*/nullptr, *host_->address());
  // TODO(https://github.com/envoyproxy/envoy/issues/23564): Handle some socket errors here.
  return true;
}

void UdpUpstream::OnCapsuleParseFailure(absl::string_view error_message) {
  if (upstream_to_downstream_ == nullptr) {
    return;
  }
  upstream_to_downstream_->onResetStream(Envoy::Http::StreamResetReason::ProtocolError,
                                         error_message);
}

} // namespace Udp
} // namespace Http
} // namespace Upstreams
} // namespace Extensions
} // namespace Envoy
