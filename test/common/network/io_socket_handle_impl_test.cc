#include "source/common/common/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/io_socket_error_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/listen_socket_impl.h"

#include "test/mocks/api/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Eq;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Network {
namespace {

TEST(IoSocketHandleImpl, TestIoSocketError) {
  EXPECT_DEBUG_DEATH(IoSocketError::create(SOCKET_ERROR_AGAIN),
                     ".*assert failure: .* Details: Didn't use getIoSocketEagainError.*");
  EXPECT_EQ(IoSocketError::IoErrorCode::Again,
            IoSocketError::getIoSocketEagainError()->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_AGAIN),
            IoSocketError::getIoSocketEagainError()->getErrorDetails());

  Api::IoErrorPtr error2 = IoSocketError::create(SOCKET_ERROR_NOT_SUP);
  EXPECT_EQ(IoSocketError::IoErrorCode::NoSupport, error2->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_NOT_SUP), error2->getErrorDetails());

  Api::IoErrorPtr error3 = IoSocketError::create(SOCKET_ERROR_AF_NO_SUP);
  EXPECT_EQ(IoSocketError::IoErrorCode::AddressFamilyNoSupport, error3->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_AF_NO_SUP), error3->getErrorDetails());

  Api::IoErrorPtr error4 = IoSocketError::create(SOCKET_ERROR_IN_PROGRESS);
  EXPECT_EQ(IoSocketError::IoErrorCode::InProgress, error4->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_IN_PROGRESS), error4->getErrorDetails());

  Api::IoErrorPtr error5 = IoSocketError::create(SOCKET_ERROR_PERM);
  EXPECT_EQ(IoSocketError::IoErrorCode::Permission, error5->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_PERM), error5->getErrorDetails());

  Api::IoErrorPtr error6 = IoSocketError::create(SOCKET_ERROR_MSG_SIZE);
  EXPECT_EQ(IoSocketError::IoErrorCode::MessageTooBig, error6->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_MSG_SIZE), error6->getErrorDetails());

  Api::IoErrorPtr error7 = IoSocketError::create(SOCKET_ERROR_INTR);
  EXPECT_EQ(IoSocketError::IoErrorCode::Interrupt, error7->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_INTR), error7->getErrorDetails());

  Api::IoErrorPtr error8 = IoSocketError::create(SOCKET_ERROR_ADDR_NOT_AVAIL);
  EXPECT_EQ(IoSocketError::IoErrorCode::AddressNotAvailable, error8->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_ADDR_NOT_AVAIL), error8->getErrorDetails());

  Api::IoErrorPtr error9 = IoSocketError::create(SOCKET_ERROR_CONNRESET);
  EXPECT_EQ(IoSocketError::IoErrorCode::ConnectionReset, error9->getErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_CONNRESET), error9->getErrorDetails());

  // Random unknown error
  Api::IoErrorPtr error10 = IoSocketError::create(123);
  EXPECT_EQ(IoSocketError::IoErrorCode::UnknownError, error10->getErrorCode());
  EXPECT_EQ(errorDetails(123), error10->getErrorDetails());
}

// A socket that the kernel aborted, such as by SOCK_DESTROY or bpf_sock_destroy(), reports
// ECONNABORTED, and the error is a reset like ECONNRESET.
TEST(IoSocketHandleImpl, ConnectionAbortedIsConnectionReset) {
  Api::IoErrorPtr error = IoSocketError::create(SOCKET_ERROR_CONNABORTED);
  EXPECT_EQ(IoSocketError::IoErrorCode::ConnectionReset, error->getErrorCode());
  EXPECT_EQ(SOCKET_ERROR_CONNABORTED, error->getSystemErrorCode());
  EXPECT_EQ(errorDetails(SOCKET_ERROR_CONNABORTED), error->getErrorDetails());
}

TEST(IoSocketHandleImpl, ConnectionAbortedIsUnknownErrorWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.report_connection_aborted_as_reset", "false"}});
  EXPECT_EQ(IoSocketError::IoErrorCode::UnknownError,
            IoSocketError::create(SOCKET_ERROR_CONNABORTED)->getErrorCode());
}

TEST(IoSocketHandleImpl, CloseWithSendRstTrueSetsLingerZeroAndCloses) {
  NiceMock<Envoy::Api::MockOsSysCalls> os_sys_calls;
  auto os_calls =
      std::make_unique<Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl>>(
          &os_sys_calls);

  os_fd_t test_fd = 42;
  IoSocketHandleImpl io_handle(test_fd);

#if ENVOY_PLATFORM_ENABLE_SEND_RST
  EXPECT_CALL(os_sys_calls, setsockopt_(test_fd, SOL_SOCKET, SO_LINGER, _, sizeof(struct linger)))
      .WillOnce([](os_fd_t, int, int, const void* optval, socklen_t) -> int {
        const auto* l = static_cast<const struct linger*>(optval);
        EXPECT_EQ(1, l->l_onoff);
        EXPECT_EQ(0, l->l_linger);
        return 0;
      });
#else
  // Abortive close is not supported on this platform, so SO_LINGER is left alone.
  EXPECT_CALL(os_sys_calls, setsockopt_(_, _, _, _, _)).Times(0);
#endif
  EXPECT_CALL(os_sys_calls, close(test_fd)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  io_handle.setAbortiveClose();
  auto res = io_handle.close();
  EXPECT_EQ(0, res.return_value_);
  EXPECT_FALSE(io_handle.isOpen());
}

TEST(IoSocketHandleImpl, LastRoundTripTimeReturnsEmptyOptionalIfGetSocketFails) {
  NiceMock<Envoy::Api::MockOsSysCalls> os_sys_calls;
  auto os_calls =
      std::make_unique<Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl>>(
          &os_sys_calls);

  EXPECT_CALL(os_sys_calls, socketTcpInfo(_, _))
      .WillOnce(Return(Api::SysCallBoolResult{false, -1}));

  IoSocketHandleImpl io_handle;
  EXPECT_THAT(io_handle.lastRoundTripTime(), Eq(std::optional<std::chrono::microseconds>{}));
}

TEST(IoSocketHandleImpl, LastRoundTripTimeReturnsRttIfSuccessful) {
  NiceMock<Envoy::Api::MockOsSysCalls> os_sys_calls;
  auto rtt = std::chrono::microseconds(35);
  auto os_calls =
      std::make_unique<Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl>>(
          &os_sys_calls);

  EXPECT_CALL(os_sys_calls, socketTcpInfo(_, _))
      .WillOnce([rtt](os_fd_t /*sockfd*/, Api::EnvoyTcpInfo* tcp_info) -> Api::SysCallBoolResult {
        tcp_info->tcpi_rtt = rtt;
        return {true, 0};
      });

  IoSocketHandleImpl io_handle;
  EXPECT_THAT(io_handle.lastRoundTripTime(),
              Eq(std::chrono::duration_cast<std::chrono::milliseconds>(rtt)));
}

TEST(IoSocketHandleImpl, InterfaceNameWithPipe) {
  std::string path = TestEnvironment::unixDomainSocketPath("foo.sock");

  const mode_t mode = 0777;
  Address::InstanceConstSharedPtr address = *Address::PipeInstance::create(path, mode);
  SocketImpl socket(Socket::Type::Stream, address, nullptr, {});

  EXPECT_TRUE(socket.ioHandle().isOpen()) << address->asString();

  Api::SysCallIntResult result = socket.bind(address);
  ASSERT_EQ(result.return_value_, 0);

  EXPECT_FALSE(socket.ioHandle().interfaceName().has_value());
}

TEST(IoSocketHandleImpl, ExplicitDoesNotSupportGetifaddrs) {

  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(Address::IpVersion::v4));

  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);

  EXPECT_CALL(os_sys_calls, supportsGetifaddrs()).WillOnce(Return(false));
  const auto maybe_interface_name = socket->ioHandle().interfaceName();
  EXPECT_FALSE(maybe_interface_name.has_value());
}

TEST(IoSocketHandleImpl, NullptrIfaddrs) {
  auto& os_syscalls_singleton = Api::OsSysCallsSingleton::get();
  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(Address::IpVersion::v4));

  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);

  EXPECT_CALL(os_sys_calls, supportsGetifaddrs()).WillRepeatedly(Return(true));
  EXPECT_CALL(os_sys_calls, getsockname(_, _, _))
      .WillOnce([&](os_fd_t sockfd, sockaddr* addr, socklen_t* addrlen) -> Api::SysCallIntResult {
        os_syscalls_singleton.getsockname(sockfd, addr, addrlen);
        return {0, 0};
      });
  EXPECT_CALL(os_sys_calls, getifaddrs(_))
      .WillOnce([&](Api::InterfaceAddressVector&) -> Api::SysCallIntResult { return {0, 0}; });

  const auto maybe_interface_name = socket->ioHandle().interfaceName();
  EXPECT_FALSE(maybe_interface_name.has_value());
}

TEST(IoSocketHandleImpl, ErrnoIfaddrs) {
  auto& os_syscalls_singleton = Api::OsSysCallsSingleton::get();
  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(Address::IpVersion::v4));

  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);

  EXPECT_CALL(os_sys_calls, supportsGetifaddrs()).WillRepeatedly(Return(true));
  EXPECT_CALL(os_sys_calls, getsockname(_, _, _))
      .WillOnce([&](os_fd_t sockfd, sockaddr* addr, socklen_t* addrlen) -> Api::SysCallIntResult {
        os_syscalls_singleton.getsockname(sockfd, addr, addrlen);
        return {0, 0};
      });
  EXPECT_CALL(os_sys_calls, getifaddrs(_))
      .WillOnce([&](Api::InterfaceAddressVector&) -> Api::SysCallIntResult {
        return {/*return_value=*/-1, /*errno=*/19};
      });

  const auto maybe_interface_name = socket->ioHandle().interfaceName();
  EXPECT_FALSE(maybe_interface_name.has_value());
}

// These control-message tests require the platform's receive-queue overflow option.
#ifdef SO_RXQ_OVFL
TEST(IoSocketHandleImpl, DroppedUdpDatagramsMsg) {
  NiceMock<Envoy::Api::MockOsSysCalls> os_sys_calls;
  auto os_calls =
      std::make_unique<Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl>>(
          &os_sys_calls);

  EXPECT_CALL(os_sys_calls, recvmsg(_, _, _))
      .WillRepeatedly([](int /*fd*/, msghdr* msg_hdr, int /*flags*/) {
        msg_hdr->msg_iovlen = 1;
        msg_hdr->msg_flags = 0;

        sockaddr_in peer_address{};
        peer_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        peer_address.sin_family = AF_INET;
        peer_address.sin_port = htons(12345);
        memcpy(msg_hdr->msg_name, &peer_address, sizeof(peer_address));
        msg_hdr->msg_namelen = sizeof(peer_address);

        struct cmsghdr* cmsg = reinterpret_cast<struct cmsghdr*>(msg_hdr->msg_control);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SO_RXQ_OVFL;
        cmsg->cmsg_len = CMSG_LEN(sizeof(uint32_t));
        uint32_t dropped = 5;
        memcpy(CMSG_DATA(cmsg), &dropped, sizeof(uint32_t));
        msg_hdr->msg_controllen = cmsg->cmsg_len;

        return Api::SysCallSizeResult{1, 0};
      });

  uint32_t dropped_packets = 0;

  char buffer[128] = {};
  Buffer::RawSlice slice{buffer, sizeof(buffer)};

  Network::IoHandle::RecvMsgOutput output(1, &dropped_packets);

  IoSocketHandleImpl io_handle;
  auto result = io_handle.recvmsg(&slice, 1, 1111, IoHandle::UdpSaveCmsgConfig(), output);
  EXPECT_EQ(result.return_value_, 1);
  EXPECT_EQ(dropped_packets, 5);

  result = io_handle.recvmsg(&slice, 1, 1111, IoHandle::UdpSaveCmsgConfig(), output);
  EXPECT_EQ(result.return_value_, 1);

  // Since the SO_RXQ_OVFL control message represents the number of dropped datagrams since socket
  // creation It's expected to see the same value after the second recvmsg call.
  EXPECT_EQ(dropped_packets, 5);
}

TEST(IoSocketHandleImpl, DroppedUdpDatagramsMmsg) {
  NiceMock<Envoy::Api::MockOsSysCalls> os_sys_calls;
  auto os_calls =
      std::make_unique<Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl>>(
          &os_sys_calls);

  EXPECT_CALL(os_sys_calls, recvmmsg(_, _, _, _, _))
      .WillRepeatedly([](int /*fd*/, mmsghdr* mmsg_hdr, unsigned int /*num*/, int /*flags*/,
                         timespec* /*tp*/) {
        mmsg_hdr[0].msg_len = 100;
        mmsg_hdr[0].msg_hdr.msg_flags = 0;

        sockaddr_in peer_address{};
        peer_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        peer_address.sin_family = AF_INET;
        peer_address.sin_port = htons(12345);
        memcpy(mmsg_hdr[0].msg_hdr.msg_name, &peer_address, sizeof(peer_address));
        mmsg_hdr[0].msg_hdr.msg_namelen = sizeof(peer_address);

        struct cmsghdr* cmsg = reinterpret_cast<struct cmsghdr*>(mmsg_hdr[0].msg_hdr.msg_control);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SO_RXQ_OVFL;
        cmsg->cmsg_len = CMSG_LEN(sizeof(uint32_t));
        uint32_t dropped = 5;
        memcpy(CMSG_DATA(cmsg), &dropped, sizeof(uint32_t));
        mmsg_hdr[0].msg_hdr.msg_controllen = cmsg->cmsg_len;

        return Api::SysCallIntResult{1, 0};
      });

  uint32_t dropped_packets = 0;

  char buffer[128] = {};
  Buffer::RawSlice slice{buffer, sizeof(buffer)};
  RawSliceArrays slices = {{slice}};

  Network::IoHandle::RecvMsgOutput output(slices.size(), &dropped_packets);

  IoSocketHandleImpl io_handle;
  auto result = io_handle.recvmmsg(slices, 1111, IoHandle::UdpSaveCmsgConfig(), output);
  EXPECT_EQ(result.return_value_, 1);
  EXPECT_EQ(output.msg_[0].msg_len_, 100);
  EXPECT_EQ(dropped_packets, 5);

  result = io_handle.recvmmsg(slices, 1111, IoHandle::UdpSaveCmsgConfig(), output);
  EXPECT_EQ(result.return_value_, 1);
  EXPECT_EQ(output.msg_[0].msg_len_, 100);

  // Since the SO_RXQ_OVFL control message represents the number of dropped datagrams since socket
  // creation It's expected to see the same value after the second recvmmsg call.
  EXPECT_EQ(dropped_packets, 5);
}

#endif

TEST(IoSocketHandleImpl, SendEmptyPayloadCallsSend) {
  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);

  uint8_t empty_payload = 0;
  EXPECT_CALL(os_sys_calls, send(_, _, 0, 0))
      .WillOnce([&](os_fd_t, void* buffer, size_t, int) -> Api::SysCallSizeResult {
        EXPECT_EQ(&empty_payload, buffer);
        return {0, 0};
      });

  IoSocketHandleImpl io_handle;
  const Api::IoCallUint64Result result = io_handle.send(&empty_payload, 0);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

TEST(IoSocketHandleImpl, SendmsgEmptyPayloadUsesDummyIovec) {
  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);

  EXPECT_CALL(os_sys_calls, sendmsg(_, _, 0))
      .WillOnce([](os_fd_t, const msghdr* message, int) -> Api::SysCallSizeResult {
        EXPECT_NE(nullptr, message->msg_name);
        EXPECT_EQ(1, message->msg_iovlen);
        EXPECT_NE(nullptr, message->msg_iov);
        if (message->msg_iov != nullptr && message->msg_iovlen == 1) {
          EXPECT_NE(nullptr, message->msg_iov[0].iov_base);
          EXPECT_EQ(0, message->msg_iov[0].iov_len);
        }
        return {0, 0};
      });

  const Address::Ipv4Instance peer_address("127.0.0.1", 1234);
  IoSocketHandleImpl io_handle;
  const Api::IoCallUint64Result result = io_handle.sendmsg(nullptr, 0, 0, nullptr, peer_address);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

class SendmsgAddressTest : public testing::Test {
protected:
  void checkDestination(std::optional<int> domain, bool v6only, const Address::InstanceBase& peer,
                        bool mapped, const Address::Ip* source = nullptr, bool empty = false) {
    testing::StrictMock<Api::MockOsSysCalls> syscalls;
    TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&syscalls);
    EXPECT_CALL(syscalls, sendmsg(_, _, 0))
        .WillOnce([&](os_fd_t, const msghdr* message, int) -> Api::SysCallSizeResult {
          const auto* destination = static_cast<const sockaddr*>(message->msg_name);
          EXPECT_EQ(mapped ? AF_INET6 : peer.sockAddr()->sa_family, destination->sa_family);
          if (mapped) {
            EXPECT_EQ(sizeof(sockaddr_in6), message->msg_namelen);
            // A regression must fail the contract without reading an IPv4 buffer as IPv6.
            if (destination->sa_family != AF_INET6 ||
                message->msg_namelen != sizeof(sockaddr_in6)) {
              return {empty ? 0 : 1, 0};
            }
            const auto* v6 = reinterpret_cast<const sockaddr_in6*>(destination);
            const auto expected = Network::Test::getV6SockAddr("::ffff:127.0.0.1", 1234);
            const auto* expected_v6 = reinterpret_cast<const sockaddr_in6*>(&expected);
            EXPECT_EQ(0, memcmp(&v6->sin6_addr, &expected_v6->sin6_addr, sizeof(in6_addr)));
            EXPECT_EQ(expected_v6->sin6_port, v6->sin6_port);
            EXPECT_EQ(0, v6->sin6_flowinfo);
            EXPECT_EQ(0, v6->sin6_scope_id);
          } else {
            EXPECT_EQ(peer.sockAddrLen(), message->msg_namelen);
            EXPECT_EQ(0, memcmp(peer.sockAddr(), destination, peer.sockAddrLen()));
          }
          EXPECT_EQ(1, message->msg_iovlen);
          EXPECT_NE(nullptr, message->msg_iov[0].iov_base);
          EXPECT_EQ(empty ? 0 : 1, message->msg_iov[0].iov_len);
          if (source != nullptr) {
            const auto* cmsg = CMSG_FIRSTHDR(message);
            EXPECT_NE(nullptr, cmsg);
            if (cmsg != nullptr) {
              EXPECT_EQ(IPPROTO_IP, cmsg->cmsg_level);
#ifdef IP_SENDSRCADDR
              EXPECT_EQ(IP_SENDSRCADDR, cmsg->cmsg_type);
              EXPECT_EQ(CMSG_LEN(sizeof(in_addr)), cmsg->cmsg_len);
              EXPECT_EQ(source->ipv4()->address(),
                        reinterpret_cast<const in_addr*>(CMSG_DATA(cmsg))->s_addr);
#else
              EXPECT_EQ(IP_PKTINFO, cmsg->cmsg_type);
              EXPECT_EQ(CMSG_LEN(sizeof(in_pktinfo)), cmsg->cmsg_len);
              const auto* info = reinterpret_cast<const in_pktinfo*>(CMSG_DATA(cmsg));
              EXPECT_EQ(0, info->ipi_ifindex);
#ifdef WIN32
              EXPECT_EQ(source->ipv4()->address(), info->ipi_addr.s_addr);
#else
              EXPECT_EQ(source->ipv4()->address(), info->ipi_spec_dst.s_addr);
#endif
#endif
            }
          } else {
            EXPECT_EQ(nullptr, message->msg_control);
            EXPECT_EQ(0, message->msg_controllen);
          }
          return {empty ? 0 : 1, 0};
        });
    IoSocketHandleImpl handle(INVALID_SOCKET, v6only, domain);
    char payload = 'x';
    Buffer::RawSlice slice{&payload, 1};
    const auto result = handle.sendmsg(empty ? nullptr : &slice, empty ? 0 : 1, 0, source, peer);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(empty ? 0 : 1, result.return_value_);
    // Conversion must not change the address used by session lookup and logging.
    EXPECT_EQ(peer.ip()->version() == Address::IpVersion::v4 ? AF_INET : AF_INET6,
              peer.sockAddr()->sa_family);
  }

#if defined(__APPLE__)
  static constexpr bool MapsIpv4 = true;
#else
  static constexpr bool MapsIpv4 = false;
#endif
  const Address::Ipv4Instance ipv4_peer_{"127.0.0.1", 1234};
};

TEST_F(SendmsgAddressTest, DualStackIpv4DestinationMatchesPlatformContract) {
  checkDestination(AF_INET6, false, ipv4_peer_, MapsIpv4);
}

TEST_F(SendmsgAddressTest, Ipv4SocketKeepsIpv4Destination) {
  checkDestination(AF_INET, false, ipv4_peer_, false);
}

TEST_F(SendmsgAddressTest, Ipv6SocketKeepsIpv6Destination) {
  const Address::Ipv6Instance peer("::1", 1234);
  checkDestination(AF_INET6, false, peer, false);
}

TEST_F(SendmsgAddressTest, V6OnlySocketDoesNotMapIpv4Destination) {
  checkDestination(AF_INET6, true, ipv4_peer_, false);
}

TEST_F(SendmsgAddressTest, UnknownDomainDoesNotMapIpv4Destination) {
  checkDestination(std::nullopt, false, ipv4_peer_, false);
}

TEST_F(SendmsgAddressTest, DualStackIpv4ReplyPreservesSourcePacketInfo) {
  const Address::Ipv4Instance source("127.0.0.1");
  checkDestination(AF_INET6, false, ipv4_peer_, MapsIpv4, source.ip());
}

TEST_F(SendmsgAddressTest, DualStackIpv4EmptyDatagramUsesDummyIovec) {
  checkDestination(AF_INET6, false, ipv4_peer_, MapsIpv4, nullptr, true);
}

TEST(IoSocketHandleImpl, WritevEmptyPayloadRemainsNoOp) {
  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);

  EXPECT_CALL(os_sys_calls, send(_, _, _, _)).Times(0);
  EXPECT_CALL(os_sys_calls, writev(_, _, _)).Times(0);

  uint8_t empty_payload = 0;
  const Buffer::RawSlice slice{&empty_payload, 0};
  IoSocketHandleImpl io_handle;
  const Api::IoCallUint64Result result = io_handle.writev(&slice, 1);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

class IoSocketHandleImplTest : public testing::TestWithParam<Network::Address::IpVersion> {};
INSTANTIATE_TEST_SUITE_P(IpVersions, IoSocketHandleImplTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(IoSocketHandleImplTest, InterfaceNameForLoopback) {
  auto socket = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(GetParam()));

  const auto maybe_interface_name = socket->ioHandle().interfaceName();

  if (Api::OsSysCallsSingleton::get().supportsGetifaddrs()) {
    EXPECT_TRUE(maybe_interface_name.has_value());
    EXPECT_TRUE(absl::StrContains(maybe_interface_name.value(), "lo"));
  } else {
    EXPECT_FALSE(maybe_interface_name.has_value());
  }
}

} // namespace

// This test wrapper is a friend class of IoSocketHandleImpl, so it has access to its private and
// protected methods.
class IoSocketHandleImplTestWrapper {
public:
  void runGetAddressTests(const int cache_size) {
    IoSocketHandleImpl io_handle(-1, false, std::nullopt, cache_size);

    // New address.
    sockaddr_storage ss = Test::getV6SockAddr("2001:DB8::1234", 51234);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1234]:51234");
    // New address.
    ss = Test::getV6SockAddr("2001:DB8::1235", 51235);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1235]:51235");

    // Access the first entry to test moving recently used entries in the cache.
    ss = Test::getV6SockAddr("2001:DB8::1234", 51234);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1234]:51234");
    // Access the last entry to test moving recently used entries in the cache.
    ss = Test::getV6SockAddr("2001:DB8::1234", 51234);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1234]:51234");

    // New address.
    ss = Test::getV6SockAddr("2001:DB8::1236", 51236);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1236]:51236");
    // New address.
    ss = Test::getV6SockAddr("2001:DB8::1237", 51237);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1237]:51237");

    // Access the second entry to test moving recently used entries in the cache.
    ss = Test::getV6SockAddr("2001:DB8::1234", 51234);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1234]:51234");

    // New address.
    ss = Test::getV6SockAddr("2001:DB8::1238", 51238);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "[2001:db8::1238]:51238");
    // New address.
    ss = Test::getV4SockAddr("213.0.113.101", 50234);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "213.0.113.101:50234");
    ss = Test::getV4SockAddr("213.0.113.102", 50235);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "213.0.113.102:50235");
    ss = Test::getV4SockAddr("213.0.113.103", 50236);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "213.0.113.103:50236");

    // Access a middle entry.
    ss = Test::getV4SockAddr("213.0.113.101", 50234);
    EXPECT_EQ(io_handle.getOrCreateEnvoyAddressInstance(ss, Test::getSockAddrLen(ss))->asString(),
              "213.0.113.101:50234");
  }
};

TEST(IoSocketHandleImpl, GetOrCreateEnvoyAddressInstance) {
  IoSocketHandleImplTestWrapper wrapper;

  // No cache.
  wrapper.runGetAddressTests(/*cache_size=*/0);

  // Cache size 1.
  wrapper.runGetAddressTests(/*cache_size=*/1);

  // Cache size 3.
  wrapper.runGetAddressTests(/*cache_size=*/3);

  // Cache size 4.
  wrapper.runGetAddressTests(/*cache_size=*/4);

  // Cache size 6.
  wrapper.runGetAddressTests(/*cache_size=*/6);

  // Cache size 10.
  wrapper.runGetAddressTests(/*cache_size=*/10);
}

TEST(IoSocketHandleImpl, RecvMsgDstAddressChecksCmsgLevel) {
  NiceMock<Envoy::Api::MockOsSysCalls> os_sys_calls;
  Envoy::TestThreadsafeSingletonInjector<Envoy::Api::OsSysCallsImpl> os_calls(&os_sys_calls);

  auto run_recvmsg = [&](int cmsg_level, int cmsg_type, const void* payload, size_t payload_len) {
    EXPECT_CALL(os_sys_calls, recvmsg(_, _, _))
        .WillOnce([cmsg_level, cmsg_type, payload, payload_len](os_fd_t /*fd*/, msghdr* msg_hdr,
                                                                int /*flags*/) {
          msg_hdr->msg_iovlen = 1;
          msg_hdr->msg_flags = 0;

          sockaddr_in peer_address{};
          peer_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
          peer_address.sin_family = AF_INET;
          peer_address.sin_port = htons(12345);
          memcpy(msg_hdr->msg_name, &peer_address, sizeof(peer_address));
          msg_hdr->msg_namelen = sizeof(peer_address);

          auto* cmsg = reinterpret_cast<cmsghdr*>(msg_hdr->msg_control);
          cmsg->cmsg_level = cmsg_level;
          cmsg->cmsg_type = cmsg_type;
          cmsg->cmsg_len = CMSG_LEN(payload_len);
          memcpy(CMSG_DATA(cmsg), payload, payload_len);
          msg_hdr->msg_controllen = cmsg->cmsg_len;

          return Api::SysCallSizeResult{1, 0};
        });

    char buffer[128] = {};
    Buffer::RawSlice slice{buffer, sizeof(buffer)};
    Network::IoHandle::RecvMsgOutput output(1, nullptr);
    IoSocketHandleImpl io_handle;
    auto result = io_handle.recvmsg(&slice, 1, 1111, IoHandle::UdpSaveCmsgConfig(), output);
    EXPECT_EQ(result.return_value_, 1);
    return output.msg_[0].local_address_;
  };

#ifdef IP_RECVDSTADDR
  constexpr int kIpv4PktInfoType = IP_RECVDSTADDR;
  in_addr v4_payload{};
  v4_payload.s_addr = htonl(INADDR_LOOPBACK);
#else
  constexpr int kIpv4PktInfoType = IP_PKTINFO;
  in_pktinfo v4_payload{};
  v4_payload.ipi_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
  auto v4_addr = run_recvmsg(IPPROTO_IP, kIpv4PktInfoType, &v4_payload, sizeof(v4_payload));
  ASSERT_NE(v4_addr, nullptr);
  EXPECT_EQ(v4_addr->asString(), "127.0.0.1:1111");

  in6_pktinfo v6_payload{};
  const sockaddr_storage v6_ss = Network::Test::getV6SockAddr("::1", 0);
  v6_payload.ipi6_addr = reinterpret_cast<const sockaddr_in6*>(&v6_ss)->sin6_addr;
  auto v6_addr = run_recvmsg(IPPROTO_IPV6, IPV6_PKTINFO, &v6_payload, sizeof(v6_payload));
  ASSERT_NE(v6_addr, nullptr);
  EXPECT_EQ(v6_addr->asString(), "[::1]:1111");

  // Mismatched cmsg_level must be ignored (on Windows IP_PKTINFO and IPV6_PKTINFO share value 19).
  EXPECT_EQ(run_recvmsg(SOL_SOCKET, IPV6_PKTINFO, &v6_payload, sizeof(v6_payload)), nullptr);
  EXPECT_EQ(run_recvmsg(SOL_SOCKET, kIpv4PktInfoType, &v4_payload, sizeof(v4_payload)), nullptr);
}

} // namespace Network
} // namespace Envoy
