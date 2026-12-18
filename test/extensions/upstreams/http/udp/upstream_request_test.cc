#include "envoy/http/header_map.h"
#include "envoy/http/protocol.h"
#include "envoy/router/router.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/io_socket_error_impl.h"
#include "source/common/network/socket_impl.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/utility.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/router.h"
#include "source/common/router/upstream_codec_filter.h"
#include "source/common/router/upstream_request.h"
#include "source/extensions/common/proxy_protocol/proxy_protocol_header.h"
#include "source/extensions/upstreams/http/udp/upstream_request.h"

#include "test/common/http/common.h"
#include "test/mocks/api/mocks.h"
#include "test/mocks/common.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/router/router_filter_interface.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Upstreams {
namespace Http {
namespace Udp {

using ::Envoy::StatusHelpers::IsOk;
using ::testing::ByMove;
using ::testing::Eq;
using ::testing::InvokeWithoutArgs;
using ::testing::NiceMock;
using ::testing::Not;
using ::testing::NotNull;
using ::testing::Return;
using ::testing::SaveArg;

class UdpUpstreamTest : public ::testing::Test {
public:
  UdpUpstreamTest() {
    auto mock_socket = std::make_unique<NiceMock<Network::MockSocket>>();
    mock_socket_ = mock_socket.get();
    mock_socket_->connection_info_provider_ = std::make_shared<Network::ConnectionInfoSetterImpl>(
        Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:10001", false), nullptr);
    EXPECT_CALL(*mock_socket_->io_handle_, createFileEvent_).WillOnce(SaveArg<1>(&file_event_cb_));
    auto mock_host = std::make_shared<NiceMock<Upstream::MockHost>>();
    mock_host_ = mock_host.get();
    ON_CALL(*mock_host_, address)
        .WillByDefault(
            Return(Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:80", false)));
    udp_upstream_ =
        std::make_unique<UdpUpstream>(&mock_upstream_to_downstream_, std::move(mock_socket),
                                      std::move(mock_host), mock_dispatcher_);
    EXPECT_NO_THROW(udp_upstream_->enableTcpTunneling());
  }

protected:
  // Makes each recvmsg call return the next payload, followed by EAGAIN. With GRO, a non-zero
  // gso_size makes the receive path split each payload into gso_size sized datagrams.
  void expectRecvmsg(const std::vector<std::string>& payloads, bool gro = false,
                     unsigned int gso_size = 0) {
    EXPECT_CALL(*mock_socket_->io_handle_, supportsUdpGro()).WillOnce(Return(gro));
    if (!gro) {
      EXPECT_CALL(*mock_socket_->io_handle_, supportsMmsg()).WillOnce(Return(false));
    }
    auto& recvmsg_call = EXPECT_CALL(*mock_socket_->io_handle_, recvmsg(_, 1, _, _, _));
    for (const std::string& payload : payloads) {
      recvmsg_call.WillOnce([payload, gso_size](Buffer::RawSlice* slices, const uint64_t, uint32_t,
                                                const Network::IoHandle::UdpSaveCmsgConfig&,
                                                Network::IoHandle::RecvMsgOutput& output) {
        memcpy(slices[0].mem_, payload.data(), payload.size());
        output.msg_[0].peer_address_ =
            Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:80", false);
        output.msg_[0].gso_size_ = gso_size;
        return Api::IoCallUint64Result(payload.size(), Api::IoError::none());
      });
    }
    recvmsg_call.WillOnce(Return(
        ByMove(Api::IoCallUint64Result(0, Network::IoSocketError::getIoSocketEagainError()))));
  }

  ::Envoy::Http::TestRequestHeaderMapImpl connect_udp_headers_{
      {":path", "/.well-known/masque/udp/foo.lyft.com/80/"},
      {"upgrade", "connect-udp"},
      {"connection", "upgrade"},
      {":authority", "example.org"}};

  NiceMock<Router::MockUpstreamToDownstream> mock_upstream_to_downstream_;
  NiceMock<Network::MockSocket>* mock_socket_;
  NiceMock<Event::MockDispatcher> mock_dispatcher_;
  NiceMock<Upstream::MockHost>* mock_host_;
  std::unique_ptr<UdpUpstream> udp_upstream_;
  Event::FileReadyCb file_event_cb_;
};

TEST_F(UdpUpstreamTest, ExchangeCapsules) {
  // Swallow the request headers and generate response headers.
  EXPECT_CALL(mock_upstream_to_downstream_, decodeHeaders)
      .WillOnce([](Envoy::Http::ResponseHeaderMapPtr&& headers, bool end_stream) {
        EXPECT_EQ(headers->getStatusValue(), "200");
        EXPECT_FALSE(end_stream);
      });
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  // Swallow read disable.
  udp_upstream_->readDisable(false);

  // Sends a capsule to upstream.
  const std::string sent_capsule_fragment =
      absl::HexStringToBytes("00"             // DATAGRAM Capsule Type
                             "08"             // Capsule Length
                             "00"             // Context ID
                             "a1a2a3a4a5a6a7" // UDP Proxying Payload
      );
  Buffer::OwnedImpl sent_capsule(sent_capsule_fragment);
  EXPECT_CALL(*mock_socket_->io_handle_, wasConnected()).WillOnce(Return(true));
  EXPECT_CALL(*mock_socket_->io_handle_, writev(_, _))
      .WillOnce([](const Buffer::RawSlice* slices, uint64_t num_slice) {
        Buffer::OwnedImpl buffer(absl::HexStringToBytes("a1a2a3a4a5a6a7"));
        EXPECT_TRUE(TestUtility::rawSlicesEqual(buffer.getRawSlices().data(), slices, num_slice));
        return Api::ioCallUint64ResultNoError();
      });
  udp_upstream_->encodeData(sent_capsule, false);

  // Receives data from upstream and converts it to capsule.
  const std::string decoded_capsule_fragment =
      absl::HexStringToBytes("00"             // DATAGRAM Capsule Type
                             "08"             // Capsule Length
                             "00"             // Context ID
                             "b1b2b3b4b5b6b7" // UDP Proxying Payload
      );
  expectRecvmsg({absl::HexStringToBytes("b1b2b3b4b5b6b7")});
  EXPECT_CALL(mock_upstream_to_downstream_,
              decodeData(BufferString(decoded_capsule_fragment), false));
  // The packet is read from the socket and delivered after the read loop.
  EXPECT_OK(file_event_cb_(Event::FileReadyType::Read));
}

TEST_F(UdpUpstreamTest, ReceivedPacketsDeliveredInOneBatch) {
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  expectRecvmsg({"ping", "pong"});
  // DATAGRAM capsule type, capsule length, context ID, then the payload.
  const std::string capsules =
      absl::HexStringToBytes("000500") + "ping" + absl::HexStringToBytes("000500") + "pong";
  EXPECT_CALL(mock_upstream_to_downstream_, decodeData(BufferString(capsules), false));
  EXPECT_OK(file_event_cb_(Event::FileReadyType::Read));
  EXPECT_EQ(udp_upstream_->bytesMeter()->wireBytesReceived(), capsules.size());
}

TEST_F(UdpUpstreamTest, NoPacketReceived) {
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  expectRecvmsg({});
  EXPECT_CALL(mock_upstream_to_downstream_, decodeData).Times(0);
  EXPECT_OK(file_event_cb_(Event::FileReadyType::Read));
}

TEST_F(UdpUpstreamTest, DestroyedWhileDeliveringReceivedPackets) {
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  expectRecvmsg({"ping", "pong"});
  // Destroys the upstream like the router does on a downstream reset.
  EXPECT_CALL(mock_upstream_to_downstream_, decodeData(_, false))
      .WillOnce(InvokeWithoutArgs([this]() { udp_upstream_.reset(); }));
  EXPECT_CALL(*mock_socket_->io_handle_, activateFileEvents).Times(0);
  EXPECT_OK(file_event_cb_(Event::FileReadyType::Read));
}

TEST_F(UdpUpstreamTest, ResetWhileDeliveringReceivedPackets) {
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  expectRecvmsg({"ping", "pong"});
  EXPECT_CALL(mock_upstream_to_downstream_, decodeData(_, false))
      .WillOnce(InvokeWithoutArgs([this]() { udp_upstream_->resetStream(); }));
  // The closed socket must not be re-armed.
  EXPECT_CALL(*mock_socket_->io_handle_, activateFileEvents).Times(0);
  EXPECT_OK(file_event_cb_(Event::FileReadyType::Read));
}

TEST_F(UdpUpstreamTest, GroReceiveUncoalescedPackets) {
  NiceMock<Api::MockOsSysCalls> mock_os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_sys_calls(&mock_os_sys_calls);
  ON_CALL(mock_os_sys_calls, supportsUdpGro()).WillByDefault(Return(true));
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  expectRecvmsg({"ping", "pong"}, /*gro=*/true, /*gso_size=*/0);
  const std::string capsules =
      absl::HexStringToBytes("000500") + "ping" + absl::HexStringToBytes("000500") + "pong";
  EXPECT_CALL(mock_upstream_to_downstream_, decodeData(BufferString(capsules), false));
  EXPECT_OK(file_event_cb_(Event::FileReadyType::Read));
}

TEST_F(UdpUpstreamTest, GroReceiveCoalescedPackets) {
  NiceMock<Api::MockOsSysCalls> mock_os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_sys_calls(&mock_os_sys_calls);
  ON_CALL(mock_os_sys_calls, supportsUdpGro()).WillByDefault(Return(true));
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  // A single recvmsg returns two coalesced 4-byte datagrams.
  expectRecvmsg({"pingpong"}, /*gro=*/true, /*gso_size=*/4);
  const std::string capsules =
      absl::HexStringToBytes("000500") + "ping" + absl::HexStringToBytes("000500") + "pong";
  EXPECT_CALL(mock_upstream_to_downstream_, decodeData(BufferString(capsules), false));
  EXPECT_OK(file_event_cb_(Event::FileReadyType::Read));
}

TEST_F(UdpUpstreamTest, CapsuleParseFailureAfterReset) {
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));
  udp_upstream_->resetStream();

  // A truncated capsule fails parsing at end of stream, but there is no downstream to reset.
  Buffer::OwnedImpl invalid_capsule(absl::HexStringToBytes("0001"));
  EXPECT_CALL(mock_upstream_to_downstream_, onResetStream).Times(0);
  udp_upstream_->encodeData(invalid_capsule, true);
}

TEST_F(UdpUpstreamTest, HeaderOnlyRequest) {
  EXPECT_CALL(mock_upstream_to_downstream_, decodeHeaders)
      .WillOnce([](Envoy::Http::ResponseHeaderMapPtr&& headers, bool end_stream) {
        EXPECT_EQ(headers->getStatusValue(), "400");
        EXPECT_TRUE(end_stream);
      });
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, true));
}

TEST_F(UdpUpstreamTest, SwallowMetadata) {
  Envoy::Http::MetadataMapVector metadata_map_vector;
  udp_upstream_->encodeMetadata(metadata_map_vector);
  EXPECT_CALL(*mock_socket_->io_handle_, sendmsg).Times(0);
}

TEST_F(UdpUpstreamTest, SwallowTrailers) {
  Envoy::Http::TestRequestTrailerMapImpl trailers{{"foo", "bar"}};
  udp_upstream_->encodeTrailers(trailers);
  EXPECT_CALL(*mock_socket_->io_handle_, sendmsg).Times(0);
}

TEST_F(UdpUpstreamTest, DatagramsDropped) {
  udp_upstream_->onDatagramsDropped(1);
  EXPECT_EQ(udp_upstream_->numOfDroppedDatagrams(), 1);
  udp_upstream_->onDatagramsDropped(3);
  EXPECT_EQ(udp_upstream_->numOfDroppedDatagrams(), 4);
}

TEST_F(UdpUpstreamTest, InvalidCapsule) {
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));
  // Sends an invalid capsule.
  const std::string invalid_capsule_fragment =
      absl::HexStringToBytes("0x1eca6a00" // DATAGRAM Capsule Type
                             "01"         // Capsule Length
                             "c0"         // Invalid VarInt62
      );
  Buffer::OwnedImpl invalid_capsule(invalid_capsule_fragment);
  EXPECT_CALL(mock_upstream_to_downstream_, onResetStream);
  udp_upstream_->encodeData(invalid_capsule, true);
}

TEST_F(UdpUpstreamTest, MalformedContextIdDatagram) {
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));
  // Sends a capsule with an invalid variable length integer.
  const std::string invalid_context_id_fragment =
      absl::HexStringToBytes("00" // DATAGRAM Capsule Type
                             "01" // Capsule Length
                             "c0" // Context ID (Invalid VarInt62)
      );
  Buffer::OwnedImpl invalid_context_id_capsule(invalid_context_id_fragment);
  EXPECT_CALL(mock_upstream_to_downstream_, onResetStream);
  udp_upstream_->encodeData(invalid_context_id_capsule, true);
}

TEST_F(UdpUpstreamTest, RemainingDataWhenStreamEnded) {
  EXPECT_CALL(mock_upstream_to_downstream_, decodeHeaders)
      .WillOnce([](Envoy::Http::ResponseHeaderMapPtr&& headers, bool end_stream) {
        EXPECT_EQ(headers->getStatusValue(), "200");
        EXPECT_FALSE(end_stream);
      });
  EXPECT_OK(udp_upstream_->encodeHeaders(connect_udp_headers_, false));

  // Sends a capsule to upstream with a large length value.
  const std::string sent_capsule_fragment =
      absl::HexStringToBytes("00"             // DATAGRAM Capsule Type
                             "ff"             // Capsule Length
                             "00"             // Context ID
                             "a1a2a3a4a5a6a7" // UDP Proxying Payload
      );
  Buffer::OwnedImpl sent_capsule(sent_capsule_fragment);
  EXPECT_CALL(mock_upstream_to_downstream_, onResetStream);
  udp_upstream_->encodeData(sent_capsule, true);
}

TEST_F(UdpUpstreamTest, SocketConnectError) {
  EXPECT_CALL(mock_upstream_to_downstream_, decodeHeaders).Times(0);
  EXPECT_CALL(*mock_socket_, connect(_)).WillOnce(Return(Api::SysCallIntResult{-1, EADDRINUSE}));
  EXPECT_THAT(udp_upstream_->encodeHeaders(connect_udp_headers_, false), Not(IsOk()));
}

class UdpConnPoolTest : public ::testing::Test {
public:
  UdpConnPoolTest() {
    ON_CALL(*mock_thread_local_cluster_.lb_.host_, address)
        .WillByDefault(
            Return(Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:80", false)));
    udp_conn_pool_ = std::make_unique<UdpConnPool>(mock_thread_local_cluster_.lb_.host_);
    EXPECT_CALL(*mock_thread_local_cluster_.lb_.host_, address).Times(2);
    EXPECT_CALL(*mock_thread_local_cluster_.lb_.host_, cluster);
    mock_thread_local_cluster_.lb_.host_->cluster_.source_address_ =
        Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:10001", false);
  }

protected:
  NiceMock<Envoy::Upstream::MockThreadLocalCluster> mock_thread_local_cluster_;
  std::unique_ptr<UdpConnPool> udp_conn_pool_;
  Router::MockGenericConnectionPoolCallbacks mock_callback_;
};

TEST_F(UdpConnPoolTest, BindToUpstreamLocalAddress) {
  EXPECT_CALL(mock_callback_, upstreamToDownstream);
  NiceMock<Network::MockConnection> downstream_connection_;
  EXPECT_CALL(mock_callback_.upstream_to_downstream_, connection)
      .WillRepeatedly(
          Return(Envoy::OptRef<const Envoy::Network::Connection>(downstream_connection_)));
  EXPECT_CALL(mock_callback_, onPoolReady);
  // Mock syscall to make the bind call succeed.
  NiceMock<Envoy::Api::MockOsSysCalls> mock_os_sys_calls;
  Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl> os_sys_calls(
      &mock_os_sys_calls);
  EXPECT_CALL(mock_os_sys_calls, bind).WillOnce(Return(Api::SysCallIntResult{0, 0}));
  udp_conn_pool_->newStream(&mock_callback_);
}

TEST_F(UdpConnPoolTest, ApplySocketOptionsFailure) {
  Upstream::UpstreamLocalAddress upstream_local_address = {
      mock_thread_local_cluster_.lb_.host_->cluster_.source_address_,
      Network::SocketOptionFactory::buildIpFreebindOptions()};
  // Return a socket option to make the setsockopt syscall is called.
  EXPECT_CALL(*mock_thread_local_cluster_.lb_.host_->cluster_.upstream_local_address_selector_,
              getUpstreamLocalAddressImpl)
      .WillOnce(Return(upstream_local_address));
  EXPECT_CALL(mock_callback_,
              onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                            "Failed to apply socket option for UDP upstream", _));
  // Mock syscall to make the setsockopt call fail.
  NiceMock<Envoy::Api::MockOsSysCalls> mock_os_sys_calls;
  Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl> os_sys_calls(
      &mock_os_sys_calls);
  // Use ON_CALL since the applyOptions call fail without calling the setsockopt_ in Windows.
  ON_CALL(mock_os_sys_calls, setsockopt_).WillByDefault(Return(-1));
  udp_conn_pool_->newStream(&mock_callback_);
}

TEST_F(UdpConnPoolTest, BindFailure) {
  EXPECT_CALL(mock_callback_,
              onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                            "Failed to bind for UDP upstream", _));
  // Mock syscall to make the bind call fail.
  NiceMock<Envoy::Api::MockOsSysCalls> mock_os_sys_calls;
  Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl> os_sys_calls(
      &mock_os_sys_calls);
  EXPECT_CALL(mock_os_sys_calls, bind).WillOnce(Return(Api::SysCallIntResult{-1, 0}));
  udp_conn_pool_->newStream(&mock_callback_);
}

TEST_F(UdpConnPoolTest, ConnectionInfoProviderHasRemoteAddress) {
  EXPECT_CALL(mock_callback_, upstreamToDownstream);
  NiceMock<Network::MockConnection> downstream_connection_;
  EXPECT_CALL(mock_callback_.upstream_to_downstream_, connection)
      .WillRepeatedly(
          Return(Envoy::OptRef<const Envoy::Network::Connection>(downstream_connection_)));

  std::string remote_address;
  auto capture_remote_address =
      [&remote_address](std::unique_ptr<Envoy::Router::GenericUpstream>&&,
                        Upstream::HostDescriptionConstSharedPtr,
                        const Network::ConnectionInfoProvider& connection_info_provider,
                        StreamInfo::StreamInfo&, std::optional<Envoy::Http::Protocol>) {
        if (connection_info_provider.remoteAddress() != nullptr) {
          remote_address = connection_info_provider.remoteAddress()->asStringView();
        }
      };
  EXPECT_CALL(mock_callback_, onPoolReady).WillOnce(capture_remote_address);
  // Mock syscall to make the bind call succeed.
  NiceMock<Envoy::Api::MockOsSysCalls> mock_os_sys_calls;
  Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl> os_sys_calls(
      &mock_os_sys_calls);
  EXPECT_CALL(mock_os_sys_calls, bind).WillOnce(Return(Api::SysCallIntResult{0, 0}));
  udp_conn_pool_->newStream(&mock_callback_);

  EXPECT_THAT(remote_address, Eq("127.0.0.1:80"));
}

} // namespace Udp
} // namespace Http
} // namespace Upstreams
} // namespace Extensions
} // namespace Envoy
