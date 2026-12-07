#include <fcntl.h>

#include "envoy/common/platform.h"

#ifndef WIN32
#include <net/if.h>

#else
#include <iphlpapi.h>
#include <winsock2.h>
#endif

#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <string>

#include "envoy/common/exception.h"
#include "envoy/config/core/v3/address.pb.h"

#include "source/common/common/thread.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/utility.h"

#include "test/mocks/api/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using ::Envoy::StatusHelpers::IsOkAndHolds;
using testing::DoAll;
using testing::Eq;
using ::testing::Not;
using testing::Return;
using testing::ReturnRef;
using testing::StrictMock;

using testing::Contains;
using testing::Key;

namespace Envoy {
namespace Network {
namespace {

TEST(NetworkUtility, WriteEmptyDatagramConnected) {
  StrictMock<MockIoHandle> io_handle;
  const Address::Ipv4Instance peer_address("127.0.0.1", 1234);

  EXPECT_CALL(io_handle, wasConnected()).WillOnce(Return(true));
  EXPECT_CALL(io_handle, send(_, 0))
      .WillOnce([](const void* buffer, size_t) -> Api::IoCallUint64Result {
        EXPECT_NE(nullptr, buffer);
        return Api::ioCallUint64ResultNoError();
      });
  EXPECT_CALL(io_handle, writev(_, _)).Times(0);
  EXPECT_CALL(io_handle, sendmsg(_, _, _, _, _)).Times(0);

  Buffer::OwnedImpl buffer;
  const Api::IoCallUint64Result result =
      Utility::writeToSocket(io_handle, buffer, nullptr, peer_address);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

TEST(NetworkUtility, WriteExplicitEmptySliceConnected) {
  StrictMock<MockIoHandle> io_handle;
  const Address::Ipv4Instance peer_address("127.0.0.1", 1234);

  EXPECT_CALL(io_handle, wasConnected()).WillOnce(Return(true));
  EXPECT_CALL(io_handle, send(_, 0)).WillOnce(Return(Api::ioCallUint64ResultNoError()));
  EXPECT_CALL(io_handle, writev(_, _)).Times(0);
  EXPECT_CALL(io_handle, sendmsg(_, _, _, _, _)).Times(0);

  uint8_t empty_payload = 0;
  Buffer::RawSlice slice{&empty_payload, 0};
  const Api::IoCallUint64Result result =
      Utility::writeToSocket(io_handle, &slice, 1, nullptr, peer_address);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

TEST(NetworkUtility, WriteEmptyDatagramUnconnected) {
  StrictMock<MockIoHandle> io_handle;
  const Address::Ipv4Instance peer_address("127.0.0.1", 1234);

  EXPECT_CALL(io_handle, wasConnected()).WillOnce(Return(false));
  EXPECT_CALL(io_handle, send(_, _)).Times(0);
  EXPECT_CALL(io_handle, writev(_, _)).Times(0);
  EXPECT_CALL(io_handle, sendmsg(_, 0, 0, nullptr, testing::Ref(peer_address)))
      .WillOnce(Return(Api::ioCallUint64ResultNoError()));

  Buffer::OwnedImpl buffer;
  const Api::IoCallUint64Result result =
      Utility::writeToSocket(io_handle, buffer, nullptr, peer_address);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

TEST(NetworkUtility, DropEmptyDatagramWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.udp_send_zero_length_datagrams", "false"}});
  const Address::Ipv4Instance peer_address("127.0.0.1", 1234);

  for (const bool connected : {false, true}) {
    StrictMock<MockIoHandle> io_handle;
    EXPECT_CALL(io_handle, wasConnected()).WillOnce(Return(connected));

    Buffer::OwnedImpl buffer;
    const Api::IoCallUint64Result result =
        Utility::writeToSocket(io_handle, buffer, nullptr, peer_address);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(0, result.return_value_);
  }
}

struct Interface {
  std::string name;
  uint32_t if_index;
};

// Helper function that returns any usable interface present while running the test.
StatusOr<Interface> getLocalNetworkInterface() {
  if (!Api::OsSysCallsSingleton::get().supportsGetifaddrs()) {
    return absl::FailedPreconditionError("getifaddrs not supported");
  }
  Api::InterfaceAddressVector interface_addresses{};
  const Api::SysCallIntResult rc = Api::OsSysCallsSingleton::get().getifaddrs(interface_addresses);
  ASSERT(rc.return_value_ == 0);
  if (!interface_addresses.empty()) {
    for (const auto& ifc : interface_addresses) {
      Interface interface;
      interface.name = ifc.interface_name_;
      interface.if_index = if_nametoindex(ifc.interface_name_.c_str());
      return interface;
    }
  }
  return absl::NotFoundError("no interface available");
}

TEST(NetworkUtility, resolveUrl) {
  EXPECT_THAT(Utility::resolveUrl("foo").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("abc://foo").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://1.2.3.4:1234/").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://127.0.0.1:8001/").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://127.0.0.1:0/foo").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://127.0.0.1:").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://192.168.3.3").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://192.168.3.3.3:0").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://192.168.3:0").status(), Not(IsOk()));

  EXPECT_THAT(Utility::resolveUrl("udp://1.2.3.4:1234/").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://127.0.0.1:8001/").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://127.0.0.1:0/foo").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://127.0.0.1:").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://192.168.3.3").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://192.168.3.3.3:0").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://192.168.3:0").status(), Not(IsOk()));

  EXPECT_THAT(Utility::resolveUrl("tcp://[::1]").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://[:::1]:1").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("tcp://foo:0").status(), Not(IsOk()));

  EXPECT_THAT(Utility::resolveUrl("udp://[::1]").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://[:::1]:1").status(), Not(IsOk()));
  EXPECT_THAT(Utility::resolveUrl("udp://foo:0").status(), Not(IsOk()));

  EXPECT_EQ("", (*Utility::resolveUrl("unix://"))->asString());
  EXPECT_EQ("foo", (*Utility::resolveUrl("unix://foo"))->asString());
  EXPECT_EQ("tmp", (*Utility::resolveUrl("unix://tmp"))->asString());
  EXPECT_EQ("tmp/server", (*Utility::resolveUrl("unix://tmp/server"))->asString());

  EXPECT_EQ("1.2.3.4:1234", (*Utility::resolveUrl("tcp://1.2.3.4:1234"))->asString());
  EXPECT_EQ("0.0.0.0:0", (*Utility::resolveUrl("tcp://0.0.0.0:0"))->asString());
  EXPECT_EQ("127.0.0.1:0", (*Utility::resolveUrl("tcp://127.0.0.1:0"))->asString());

  EXPECT_EQ("[::1]:1", (*Utility::resolveUrl("tcp://[::1]:1"))->asString());
  EXPECT_EQ("[::]:0", (*Utility::resolveUrl("tcp://[::]:0"))->asString());
  EXPECT_EQ("[1::2:3]:4", (*Utility::resolveUrl("tcp://[1::2:3]:4"))->asString());
  EXPECT_EQ("[a::1]:0", (*Utility::resolveUrl("tcp://[a::1]:0"))->asString());
  EXPECT_EQ("[a:b:c:d::]:0", (*Utility::resolveUrl("tcp://[a:b:c:d::]:0"))->asString());

  EXPECT_EQ("1.2.3.4:1234", (*Utility::resolveUrl("udp://1.2.3.4:1234"))->asString());
  EXPECT_EQ("0.0.0.0:0", (*Utility::resolveUrl("udp://0.0.0.0:0"))->asString());
  EXPECT_EQ("127.0.0.1:0", (*Utility::resolveUrl("udp://127.0.0.1:0"))->asString());

  EXPECT_EQ("[::1]:1", (*Utility::resolveUrl("udp://[::1]:1"))->asString());
  EXPECT_EQ("[::]:0", (*Utility::resolveUrl("udp://[::]:0"))->asString());
  EXPECT_EQ("[1::2:3]:4", (*Utility::resolveUrl("udp://[1::2:3]:4"))->asString());
  EXPECT_EQ("[a::1]:0", (*Utility::resolveUrl("udp://[a::1]:0"))->asString());
  EXPECT_EQ("[a:b:c:d::]:0", (*Utility::resolveUrl("udp://[a:b:c:d::]:0"))->asString());
}

TEST(NetworkUtility, urlFromDatagramAddress) {
  // UDP and unix URLs should be reversible with resolveUrl and urlFromDatagramAddress.
  std::vector<std::string> urls{
      "udp://[::1]:1", "udp://[a:b:c:d::]:0", "udp://1.2.3.4:1234", "unix://foo", "unix://",
  };
  for (const std::string& url : urls) {
    EXPECT_EQ(url, Utility::urlFromDatagramAddress(**Utility::resolveUrl(url)));
  }
}

TEST(NetworkUtility, socketTypeFromUrl) {
  EXPECT_THAT(Utility::socketTypeFromUrl("foo"), Not(IsOk()));
  EXPECT_THAT(Utility::socketTypeFromUrl("abc://foo"), Not(IsOk()));

  EXPECT_EQ(Network::Socket::Type::Stream, *Utility::socketTypeFromUrl("unix://"));
  EXPECT_EQ(Network::Socket::Type::Stream, *Utility::socketTypeFromUrl("unix://foo"));
  EXPECT_EQ(Network::Socket::Type::Stream, *Utility::socketTypeFromUrl("unix://tmp/server"));

  EXPECT_EQ(Network::Socket::Type::Stream, *Utility::socketTypeFromUrl("tcp://1.2.3.4:1234"));
  EXPECT_EQ(Network::Socket::Type::Stream, *Utility::socketTypeFromUrl("tcp://0.0.0.0:0"));
  EXPECT_EQ(Network::Socket::Type::Stream, *Utility::socketTypeFromUrl("tcp://[::1]:1"));

  EXPECT_EQ(Network::Socket::Type::Datagram, *Utility::socketTypeFromUrl("udp://1.2.3.4:1234"));
  EXPECT_EQ(Network::Socket::Type::Datagram, *Utility::socketTypeFromUrl("udp://0.0.0.0:0"));
  EXPECT_EQ(Network::Socket::Type::Datagram, *Utility::socketTypeFromUrl("udp://[::1]:1"));
}

TEST(NetworkUtility, ParseInternetAddress) {
  EXPECT_EQ(Utility::parseInternetAddressNoThrow(""), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("1.2.3"), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("1.2.3.4.5"), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("1.2.3.256"), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("foo"), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("0:0:0:0"), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("fffff::"), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("/foo"), nullptr);

  // TODO(#24326): make windows getaddrinfo more strict. See below example.
#ifndef WIN32
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("[::]"), nullptr);
  EXPECT_EQ(Utility::parseInternetAddressNoThrow("[::1]:1"), nullptr);
#endif

  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow(""));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("1.2.3"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("1.2.3.4.5"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("1.2.3.256"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("foo"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("0:0:0:0"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("fffff::"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("/foo"));

#ifndef WIN32
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("[::]"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("[::1]:1"));
#else
  // TODO(#24326): make windows getaddrinfo more strict.
  EXPECT_EQ("[::]:0", Utility::parseInternetAddressNoThrow("[::]")->asString());
  EXPECT_EQ("[::1]:0", Utility::parseInternetAddressNoThrow("[::1]:1")->asString());
#endif
  EXPECT_EQ(nullptr, Utility::parseInternetAddressNoThrow("fe80::1%"));

  EXPECT_EQ("1.2.3.4:0", Utility::parseInternetAddressNoThrow("1.2.3.4")->asString());
  EXPECT_EQ("0.0.0.0:0", Utility::parseInternetAddressNoThrow("0.0.0.0")->asString());
  EXPECT_EQ("127.0.0.1:0", Utility::parseInternetAddressNoThrow("127.0.0.1")->asString());

  EXPECT_EQ("1.2.3.4:0", Utility::parseInternetAddressNoThrow("1.2.3.4")->asString());
  EXPECT_EQ("0.0.0.0:0", Utility::parseInternetAddressNoThrow("0.0.0.0")->asString());
  EXPECT_EQ("127.0.0.1:0", Utility::parseInternetAddressNoThrow("127.0.0.1")->asString());

  EXPECT_EQ("[::1]:0", Utility::parseInternetAddressNoThrow("::1")->asString());
  EXPECT_EQ("[::]:0", Utility::parseInternetAddressNoThrow("::")->asString());
  EXPECT_EQ("[1::2:3]:0", Utility::parseInternetAddressNoThrow("1::2:3")->asString());
  EXPECT_EQ("[a::1]:0", Utility::parseInternetAddressNoThrow("a::1")->asString());
  EXPECT_EQ("[a:b:c:d::]:0", Utility::parseInternetAddressNoThrow("a:b:c:d::")->asString());

  EXPECT_EQ("[::1]:0", Utility::parseInternetAddressNoThrow("::1")->asString());
  EXPECT_EQ("[::]:0", Utility::parseInternetAddressNoThrow("::")->asString());
  EXPECT_EQ("[1::2:3]:0", Utility::parseInternetAddressNoThrow("1::2:3")->asString());
  EXPECT_EQ("[a::1]:0", Utility::parseInternetAddressNoThrow("a::1")->asString());
  EXPECT_EQ("[a:b:c:d::]:0", Utility::parseInternetAddressNoThrow("a:b:c:d::")->asString());

  StatusOr<Interface> ifc = getLocalNetworkInterface();
  if (ifc.ok()) {
    EXPECT_EQ(
        absl::StrCat("[fe80::1%", ifc->if_index, "]:0"),
        Utility::parseInternetAddressNoThrow(absl::StrCat("fe80::1%", ifc->name))->asString());
    EXPECT_EQ(
        absl::StrCat("[fe80::1%", ifc->if_index, "]:0"),
        Utility::parseInternetAddressNoThrow(absl::StrCat("fe80::1%", ifc->if_index))->asString());
    EXPECT_NE(*Utility::parseInternetAddressNoThrow("fe80::1"),
              *Utility::parseInternetAddressNoThrow(absl::StrCat("fe80::1%", ifc->if_index)));
  }
}

TEST(NetworkUtility, ParseInternetAddressAndPort) {
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3.4"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3.4::1"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:-1"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow(":1"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow(" :1"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3:1"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3.4]:2"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:65536"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:8008/"));

  EXPECT_EQ("0.0.0.0:0", Utility::parseInternetAddressAndPortNoThrow("0.0.0.0:0")->asString());
  EXPECT_EQ("255.255.255.255:65535",
            Utility::parseInternetAddressAndPortNoThrow("255.255.255.255:65535")->asString());
  EXPECT_EQ("127.0.0.1:0", Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:0")->asString());

  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow(""));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("::1"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("::"));

  // TODO(#24326): make windows getaddrinfo more strict. See above example.
#ifndef WIN32
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[[::]]:1"));
#endif
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[::]:1]:2"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("]:[::1]:2"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[1.2.3.4:0"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[1.2.3.4]:0"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[::]:"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[::]:-1"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[::]:bogus"));
  EXPECT_EQ(nullptr, Utility::parseInternetAddressAndPortNoThrow("[1::1]:65536"));

  EXPECT_EQ("[::]:0", Utility::parseInternetAddressAndPortNoThrow("[::]:0")->asString());
  EXPECT_EQ("[1::1]:65535",
            Utility::parseInternetAddressAndPortNoThrow("[1::1]:65535")->asString());
  EXPECT_EQ("[::1]:0", Utility::parseInternetAddressAndPortNoThrow("[::1]:0")->asString());
}

TEST(NetworkUtility, GetAddressWithPort) {
  // Test basic IPv4.
  auto addr_v4 = std::make_shared<Address::Ipv4Instance>("1.2.3.4", 80);
  auto addr_v4_new_port = Utility::getAddressWithPort(*addr_v4, 8080);
  EXPECT_EQ("1.2.3.4:8080", addr_v4_new_port->asString());
  EXPECT_EQ(Address::IpVersion::v4, addr_v4_new_port->ip()->version());

  // Test basic IPv6.
  auto addr_v6 = std::make_shared<Address::Ipv6Instance>("::1", 80);
  auto addr_v6_new_port = Utility::getAddressWithPort(*addr_v6, 8080);
  EXPECT_EQ("[::1]:8080", addr_v6_new_port->asString());
  EXPECT_EQ(Address::IpVersion::v6, addr_v6_new_port->ip()->version());

  // Test IPv6 with scope ID.
  sockaddr_in6 scoped_addr;
  memset(&scoped_addr, 0, sizeof(scoped_addr));
  scoped_addr.sin6_family = AF_INET6;
  EXPECT_EQ(1, inet_pton(AF_INET6, "fe80::1", &scoped_addr.sin6_addr));
  scoped_addr.sin6_port = htons(80);
  scoped_addr.sin6_scope_id = 5;

  auto addr_v6_scoped = std::make_shared<Address::Ipv6Instance>(scoped_addr);
  EXPECT_EQ("[fe80::1%5]:80", addr_v6_scoped->asString());
  EXPECT_EQ(5u, addr_v6_scoped->ip()->ipv6()->scopeId());

  auto addr_v6_scoped_new_port = Utility::getAddressWithPort(*addr_v6_scoped, 8080);
  EXPECT_EQ("[fe80::1%5]:8080", addr_v6_scoped_new_port->asString());
  EXPECT_EQ(Address::IpVersion::v6, addr_v6_scoped_new_port->ip()->version());
  EXPECT_EQ(5u, addr_v6_scoped_new_port->ip()->ipv6()->scopeId());
  EXPECT_EQ(8080u, addr_v6_scoped_new_port->ip()->port());

  // Verify v6only is preserved.
  sockaddr_in6 v6only_addr;
  memset(&v6only_addr, 0, sizeof(v6only_addr));
  v6only_addr.sin6_family = AF_INET6;
  EXPECT_EQ(1, inet_pton(AF_INET6, "::1", &v6only_addr.sin6_addr));
  v6only_addr.sin6_port = htons(80);
  auto addr_v6only_false = std::make_shared<Address::Ipv6Instance>(v6only_addr, false);
  EXPECT_FALSE(addr_v6only_false->ip()->ipv6()->v6only());
  auto addr_v6only_false_new_port = Utility::getAddressWithPort(*addr_v6only_false, 8080);
  EXPECT_FALSE(addr_v6only_false_new_port->ip()->ipv6()->v6only());

  // Verify custom SocketInterface is preserved for IPv4 and IPv6.
  MockSocketInterface custom_socket_interface({Address::IpVersion::v4, Address::IpVersion::v6});
  auto addr_v4_custom_sock =
      std::make_shared<Address::Ipv4Instance>("1.2.3.4", 80, &custom_socket_interface);
  auto addr_v4_custom_sock_new_port = Utility::getAddressWithPort(*addr_v4_custom_sock, 8080);
  EXPECT_EQ(&custom_socket_interface, &addr_v4_custom_sock_new_port->socketInterface());

  auto addr_v6_custom_sock =
      std::make_shared<Address::Ipv6Instance>("::1", 80, &custom_socket_interface);
  auto addr_v6_custom_sock_new_port = Utility::getAddressWithPort(*addr_v6_custom_sock, 8080);
  EXPECT_EQ(&custom_socket_interface, &addr_v6_custom_sock_new_port->socketInterface());

  for (const auto& address : {addr_v4_custom_sock->withNetworkNamespace("/test/netns"),
                              addr_v6_custom_sock->withNetworkNamespace("/test/netns")}) {
    EXPECT_EQ("/test/netns", Utility::getAddressWithPort(*address, 0)->networkNamespace());
  }
}

class NetworkUtilityGetLocalAddress : public testing::TestWithParam<Address::IpVersion> {};

INSTANTIATE_TEST_SUITE_P(IpVersions, NetworkUtilityGetLocalAddress,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

ACTION_P(SetArg2Int, val) { *(static_cast<int*>(arg2)) = val; }

ACTION_P(SetArg2Uint32, val) { *(static_cast<uint32_t*>(arg2)) = val; }

ACTION_P(SetArg1Sockaddr, val) {
  const sockaddr_in& sin = reinterpret_cast<const sockaddr_in&>(val);
  (reinterpret_cast<sockaddr_in*>(arg1))->sin_addr = sin.sin_addr;
  (reinterpret_cast<sockaddr_in*>(arg1))->sin_family = sin.sin_family;
  (reinterpret_cast<sockaddr_in*>(arg1))->sin_port = sin.sin_port;
}

ACTION_P(SetArg1Sockaddr6, val) {
  const sockaddr_in6& sin6 = reinterpret_cast<const sockaddr_in6&>(val);
  (reinterpret_cast<sockaddr_in6*>(arg1))->sin6_addr = sin6.sin6_addr;
  (reinterpret_cast<sockaddr_in6*>(arg1))->sin6_family = sin6.sin6_family;
  (reinterpret_cast<sockaddr_in6*>(arg1))->sin6_port = sin6.sin6_port;
}

ACTION_P(SetArg2Sockaddr, val) {
  const sockaddr_in& sin = reinterpret_cast<const sockaddr_in&>(val);
  (static_cast<sockaddr_in*>(arg2))->sin_addr = sin.sin_addr;
  (static_cast<sockaddr_in*>(arg2))->sin_family = sin.sin_family;
  (static_cast<sockaddr_in*>(arg2))->sin_port = sin.sin_port;
}

ACTION_P(SetArg2Sockaddr6, val) {
  const sockaddr_in6& sin6 = reinterpret_cast<const sockaddr_in6&>(val);
  (static_cast<sockaddr_in6*>(arg2))->sin6_addr = sin6.sin6_addr;
  (static_cast<sockaddr_in6*>(arg2))->sin6_family = sin6.sin6_family;
  (static_cast<sockaddr_in6*>(arg2))->sin6_port = sin6.sin6_port;
}

TEST_P(NetworkUtilityGetLocalAddress, GetLocalAddress) {
  auto ip_version = GetParam();
  auto local_address = Utility::getLocalAddress(ip_version);
  EXPECT_NE(nullptr, local_address);
  EXPECT_EQ(ip_version, local_address->ip()->version());
  if (ip_version == Address::IpVersion::v6) {
    EXPECT_EQ(0u, local_address->ip()->ipv6()->scopeId());
  }
}

TEST_P(NetworkUtilityGetLocalAddress, GetLocalAddressGetifaddrsFailure) {
  Api::SysCallIntResult rc;
  rc.return_value_ = -1;
  rc.errno_ = 42;
  testing::StrictMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);
  EXPECT_CALL(os_sys_calls, supportsGetifaddrs()).WillRepeatedly(Return(true));
  EXPECT_CALL(os_sys_calls, getifaddrs(_)).WillRepeatedly(Return(rc));
  Address::IpVersion ip_version = GetParam();
  Address::InstanceConstSharedPtr expected_address;
  if (ip_version == Address::IpVersion::v6) {
    expected_address = std::make_shared<Address::Ipv6Instance>("::1");
  } else {
    expected_address = std::make_shared<Address::Ipv4Instance>("127.0.0.1");
  }
  Address::InstanceConstSharedPtr local_address = Utility::getLocalAddress(ip_version);
  EXPECT_EQ(ip_version, local_address->ip()->version());
  EXPECT_NE(nullptr, local_address);
  EXPECT_EQ(*expected_address, *local_address);
}

TEST(NetworkUtility, GetOriginalDst) {
  testing::NiceMock<Network::MockConnectionSocket> socket;
#ifdef SOL_IP
  EXPECT_CALL(socket, ipVersion()).WillOnce(testing::Return(std::nullopt));
#endif
  EXPECT_EQ(nullptr, Utility::getOriginalDst(socket));

#ifdef SOL_IP
  EXPECT_CALL(socket, addressType()).WillOnce(testing::Return(Address::Type::Pipe));
#endif
  EXPECT_EQ(nullptr, Utility::getOriginalDst(socket));

#ifdef SOL_IP
  sockaddr_storage storage;
  testing::NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);
  EXPECT_CALL(socket, addressType()).WillRepeatedly(Return(Address::Type::Ip));

  auto& sin = reinterpret_cast<sockaddr_in&>(storage);
  sin.sin_family = AF_INET;
  sin.sin_port = htons(9527);
  sin.sin_addr.s_addr = inet_addr("12.34.56.78");
  EXPECT_CALL(socket, ipVersion()).WillRepeatedly(Return(Address::IpVersion::v4));
  // Socket gets original dst from SO_ORIGINAL_DST while connection tracking enabled
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IP), Eq(SO_ORIGINAL_DST), _, _))
      .WillOnce(DoAll(SetArg2Sockaddr(storage), Return(Api::SysCallIntResult{0, 0})));
  EXPECT_EQ("12.34.56.78:9527", Utility::getOriginalDst(socket)->asString());

  // Invalid family returned by SO_ORIGINAL_DST should cause addressFromSockAddr to fail and
  // getOriginalDst to return nullptr
  sin.sin_family = AF_UNSPEC;
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IP), Eq(SO_ORIGINAL_DST), _, _))
      .WillOnce(DoAll(SetArg2Sockaddr(storage), Return(Api::SysCallIntResult{0, 0})));
  EXPECT_EQ(nullptr, Utility::getOriginalDst(socket));

  sin.sin_family = AF_INET;
#ifndef WIN32
  // Transparent socket gets original dst from local address while connection tracking disabled
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IP), Eq(SO_ORIGINAL_DST), _, _))
      .WillOnce(Return(Api::SysCallIntResult{-1, 0}));
  EXPECT_CALL(os_sys_calls, supportsIpTransparent(Address::IpVersion::v4)).WillOnce(Return(true));
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IP), Eq(IP_TRANSPARENT), _, _))
      .WillOnce(DoAll(SetArg2Int(1), Return(Api::SysCallIntResult{0, 0})));
  EXPECT_CALL(os_sys_calls, getsockname(_, _, _))
      .WillOnce(DoAll(SetArg1Sockaddr(storage), SetArg2Uint32(sizeof(sockaddr_in)),
                      Return(Api::SysCallIntResult{0, 0})));
  EXPECT_EQ("12.34.56.78:9527", Utility::getOriginalDst(socket)->asString());
  // Non-transparent socket fails to get original dst while connection tracking disabled
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IP), Eq(SO_ORIGINAL_DST), _, _))
      .WillOnce(Return(Api::SysCallIntResult{-1, 0}));
  EXPECT_CALL(os_sys_calls, supportsIpTransparent(Address::IpVersion::v4)).WillOnce(Return(true));
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IP), Eq(IP_TRANSPARENT), _, _))
      .WillOnce(DoAll(SetArg2Int(0), Return(Api::SysCallIntResult{0, 0})));
  EXPECT_EQ(nullptr, Utility::getOriginalDst(socket));
#endif // WIN32

  auto& sin6 = reinterpret_cast<sockaddr_in6&>(storage);
  sin6.sin6_family = AF_INET6;
  sin6.sin6_port = htons(9527);
  EXPECT_EQ(1, inet_pton(AF_INET6, "12::34", &sin6.sin6_addr));
  EXPECT_CALL(socket, ipVersion()).WillRepeatedly(Return(Address::IpVersion::v6));
  // Socket gets original dst from SO_ORIGINAL_DST while connection tracking enabled
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IPV6), Eq(IP6T_SO_ORIGINAL_DST), _, _))
      .WillOnce(DoAll(SetArg2Sockaddr6(storage), Return(Api::SysCallIntResult{0, 0})));
  EXPECT_EQ("[12::34]:9527", Utility::getOriginalDst(socket)->asString());
#ifndef WIN32
  // Transparent socket gets original dst from local address while connection tracking disabled
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IPV6), Eq(IP6T_SO_ORIGINAL_DST), _, _))
      .WillOnce(Return(Api::SysCallIntResult{-1, 0}));
  EXPECT_CALL(os_sys_calls, supportsIpTransparent(Address::IpVersion::v6)).WillOnce(Return(true));
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IPV6), Eq(IPV6_TRANSPARENT), _, _))
      .WillOnce(DoAll(SetArg2Int(1), Return(Api::SysCallIntResult{0, 0})));
  EXPECT_CALL(os_sys_calls, getsockname(_, _, _))
      .WillOnce(DoAll(SetArg1Sockaddr6(storage), SetArg2Uint32(sizeof(sockaddr_in6)),
                      Return(Api::SysCallIntResult{0, 0})));
  EXPECT_EQ("[12::34]:9527", Utility::getOriginalDst(socket)->asString());
  // Non-transparent socket fails to get original dst while connection tracking disabled
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IPV6), Eq(IP6T_SO_ORIGINAL_DST), _, _))
      .WillOnce(Return(Api::SysCallIntResult{-1, 0}));
  EXPECT_CALL(os_sys_calls, supportsIpTransparent(Address::IpVersion::v6)).WillOnce(Return(true));
  EXPECT_CALL(socket, getSocketOption(Eq(SOL_IPV6), Eq(IPV6_TRANSPARENT), _, _))
      .WillOnce(DoAll(SetArg2Int(0), Return(Api::SysCallIntResult{0, 0})));
  EXPECT_EQ(nullptr, Utility::getOriginalDst(socket));
#endif // WIN32

#endif // SOL_IP
}

TEST(NetworkUtility, LocalConnection) {
  testing::NiceMock<Network::MockConnectionSocket> socket;

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  socket.connection_info_provider_->setRemoteAddress(
      *Network::Address::PipeInstance::create("/pipe/path"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      *Network::Address::PipeInstance::create("/pipe/path"));
  socket.connection_info_provider_->setRemoteAddress(
      *Network::Address::PipeInstance::create("/pipe/path"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.2"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("4.4.4.4"));
  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("8.8.8.8"));
  EXPECT_FALSE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("4.4.4.4"));
  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("4.4.4.4"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("4.4.4.4", 1234));
  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("4.4.4.4", 4321));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::1"));
  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::1"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::2"));
  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::1"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::3"));
  EXPECT_FALSE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::2"));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::2", 4321));
  socket.connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv6Instance>("::2", 1234));
  EXPECT_TRUE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));

  socket.connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv6Instance>("fd00::"));
  EXPECT_FALSE(Utility::isSameIpOrLoopback(socket.connectionInfoProvider()));
}

TEST(NetworkUtility, InternalAddress) {
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv4Instance("127.0.0.1")));
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv4Instance("10.0.0.1")));
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv4Instance("192.168.0.0")));
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv4Instance("172.16.0.0")));
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv4Instance("172.30.2.1")));
  EXPECT_FALSE(Utility::isInternalAddress(Address::Ipv4Instance("192.167.0.0")));
  EXPECT_FALSE(Utility::isInternalAddress(Address::Ipv4Instance("172.32.0.0")));
  EXPECT_FALSE(Utility::isInternalAddress(Address::Ipv4Instance("11.0.0.1")));

  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv6Instance("fd00::")));
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv6Instance("::1")));
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv6Instance("fdff::")));
  EXPECT_TRUE(Utility::isInternalAddress(Address::Ipv6Instance("fd01::")));
  EXPECT_TRUE(
      Utility::isInternalAddress(Address::Ipv6Instance("fd12:3456:7890:1234:5678:9012:3456:7890")));
  EXPECT_FALSE(Utility::isInternalAddress(Address::Ipv6Instance("fd::")));
  EXPECT_FALSE(Utility::isInternalAddress(Address::Ipv6Instance("::")));
  EXPECT_FALSE(Utility::isInternalAddress(Address::Ipv6Instance("fc00::")));
  EXPECT_FALSE(Utility::isInternalAddress(Address::Ipv6Instance("fe00::")));

  EXPECT_FALSE(Utility::isInternalAddress(**Address::PipeInstance::create("/hello")));
}

TEST(NetworkUtility, LoopbackAddress) {
  {
    Address::Ipv4Instance address("127.0.0.1");
    EXPECT_TRUE(Utility::isLoopbackAddress(address));
  }
  {
    Address::Ipv4Instance address("10.0.0.1");
    EXPECT_FALSE(Utility::isLoopbackAddress(address));
  }
  {
    auto address = *Address::PipeInstance::create("/foo");
    EXPECT_FALSE(Utility::isLoopbackAddress(*address));
  }
  {
    Address::Ipv6Instance address("::1");
    EXPECT_TRUE(Utility::isLoopbackAddress(address));
  }
  {
    Address::Ipv6Instance address("::");
    EXPECT_FALSE(Utility::isLoopbackAddress(address));
  }
  EXPECT_EQ("127.0.0.1:0", Utility::getCanonicalIpv4LoopbackAddress()->asString());
  EXPECT_EQ("[::1]:0", Utility::getIpv6LoopbackAddress()->asString());
}

TEST(NetworkUtility, AnyAddress) {
  {
    Address::InstanceConstSharedPtr any = Utility::getIpv4AnyAddress();
    ASSERT_NE(any, nullptr);
    EXPECT_EQ(any->type(), Address::Type::Ip);
    EXPECT_EQ(any->ip()->version(), Address::IpVersion::v4);
    EXPECT_EQ(any->asString(), "0.0.0.0:0");
    EXPECT_EQ(any, Utility::getIpv4AnyAddress());
  }
  {
    Address::InstanceConstSharedPtr any = Utility::getIpv6AnyAddress();
    ASSERT_NE(any, nullptr);
    EXPECT_EQ(any->type(), Address::Type::Ip);
    EXPECT_EQ(any->ip()->version(), Address::IpVersion::v6);
    EXPECT_EQ(any->asString(), "[::]:0");
    EXPECT_EQ(any, Utility::getIpv6AnyAddress());
  }
}

TEST(NetworkUtility, ParseProtobufAddress) {
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_socket_address()->set_address("127.0.0.1");
    proto_address.mutable_socket_address()->set_port_value(1234);
    EXPECT_EQ("127.0.0.1:1234",
              Utility::protobufAddressToAddressNoThrow(proto_address)->asString());
  }
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_socket_address()->set_address("::1");
    proto_address.mutable_socket_address()->set_port_value(1234);
    EXPECT_EQ("[::1]:1234", Utility::protobufAddressToAddressNoThrow(proto_address)->asString());
  }
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_socket_address()->set_address("::1");
    proto_address.mutable_socket_address()->set_port_value(1234);
    proto_address.mutable_socket_address()->set_network_namespace_filepath("/proc/test-ns/ns/net");
    EXPECT_EQ("[::1]:1234", Utility::protobufAddressToAddressNoThrow(proto_address)->asString());
    EXPECT_EQ("/proc/test-ns/ns/net",
              Utility::protobufAddressToAddressNoThrow(proto_address)->networkNamespace().value());
  }
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_pipe()->set_path("/tmp/unix-socket");
    EXPECT_EQ("/tmp/unix-socket",
              Utility::protobufAddressToAddressNoThrow(proto_address)->asString());
  }
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_envoy_internal_address()->set_server_listener_name("internal_listener");
    proto_address.mutable_envoy_internal_address()->set_endpoint_id("12345");
    EXPECT_EQ("envoy://internal_listener/12345",
              Utility::protobufAddressToAddressNoThrow(proto_address)->asString());
  }
#if defined(__linux__)
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_pipe()->set_path("@/tmp/abstract-unix-socket");
    EXPECT_EQ("@/tmp/abstract-unix-socket",
              Utility::protobufAddressToAddressNoThrow(proto_address)->asString());
  }
#endif
}

TEST(NetworkUtility, AddressToProtobufAddress) {
  {
    envoy::config::core::v3::Address proto_address;
    Address::Ipv4Instance address("127.0.0.1");
    Utility::addressToProtobufAddress(address, proto_address);
    EXPECT_EQ(true, proto_address.has_socket_address());
    EXPECT_EQ("127.0.0.1", proto_address.socket_address().address());
    EXPECT_EQ(0, proto_address.socket_address().port_value());
  }
  {
    envoy::config::core::v3::Address proto_address;
    auto address = *Address::PipeInstance::create("/hello");
    Utility::addressToProtobufAddress(*address, proto_address);
    EXPECT_EQ(true, proto_address.has_pipe());
    EXPECT_EQ("/hello", proto_address.pipe().path());
  }
  {
    envoy::config::core::v3::Address proto_address;
    Address::EnvoyInternalInstance address("internal_address", "endpoint_id");
    Utility::addressToProtobufAddress(address, proto_address);
    EXPECT_TRUE(proto_address.has_envoy_internal_address());
    EXPECT_EQ("internal_address", proto_address.envoy_internal_address().server_listener_name());
    EXPECT_EQ("endpoint_id", proto_address.envoy_internal_address().endpoint_id());
  }
  {
    envoy::config::core::v3::Address proto_address;
    Address::Ipv6Instance address("::1", 1234, nullptr, true, "/proc/1234/ns/net");
    Utility::addressToProtobufAddress(address, proto_address);
    EXPECT_TRUE(proto_address.has_socket_address());
    EXPECT_EQ("::1", proto_address.socket_address().address());
    EXPECT_EQ(1234, proto_address.socket_address().port_value());
    EXPECT_EQ("/proc/1234/ns/net", proto_address.socket_address().network_namespace_filepath());
  }
}

TEST(NetworkUtility, ProtobufAddressSocketType) {
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_socket_address();
    EXPECT_EQ(Socket::Type::Stream, Utility::protobufAddressSocketType(proto_address));
  }
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_socket_address()->set_protocol(
        envoy::config::core::v3::SocketAddress::TCP);
    EXPECT_EQ(Socket::Type::Stream, Utility::protobufAddressSocketType(proto_address));
  }
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_socket_address()->set_protocol(
        envoy::config::core::v3::SocketAddress::UDP);
    EXPECT_EQ(Socket::Type::Datagram, Utility::protobufAddressSocketType(proto_address));
  }
  {
    envoy::config::core::v3::Address proto_address;
    proto_address.mutable_pipe();
    EXPECT_EQ(Socket::Type::Stream, Utility::protobufAddressSocketType(proto_address));
  }
}

TEST(AbslUint128, TestByteOrder) {
#if defined(ABSL_IS_BIG_ENDIAN)
  auto flip_order_for_endianness = [](const absl::uint128& input) {
    return absl::MakeUint128(__builtin_bswap64(absl::Uint128Low64(input)),
                             __builtin_bswap64(absl::Uint128High64(input)));
  };
#else
  auto flip_order_for_endianness = [](const absl::uint128& input) { return input; };
#endif
  {
    Address::Ipv6Instance address("::1");
    uint64_t high = 0x100000000000000;
    EXPECT_EQ(flip_order_for_endianness(absl::MakeUint128(high, 0)),
              address.ip()->ipv6()->address());
    EXPECT_EQ(flip_order_for_endianness(absl::MakeUint128(high, 0)),
              Utility::Ip6htonl(Utility::Ip6ntohl(address.ip()->ipv6()->address())));

    EXPECT_EQ(absl::uint128(1), Utility::Ip6ntohl(address.ip()->ipv6()->address()));
  }
  {
    Address::Ipv6Instance address("1::");
    EXPECT_EQ(flip_order_for_endianness(absl::uint128(256)), address.ip()->ipv6()->address());
    EXPECT_EQ(flip_order_for_endianness(absl::uint128(256)),
              Utility::Ip6htonl(Utility::Ip6ntohl(address.ip()->ipv6()->address())));

    uint64_t high = 0x001000000000000;
    EXPECT_EQ(absl::MakeUint128(high, 0), Utility::Ip6ntohl(address.ip()->ipv6()->address()));
  }
  {
    Address::Ipv6Instance address("2001:abcd:ef01:2345:6789:abcd:ef01:234");
    uint64_t low = 0x452301EFCDAB0120;
    uint64_t high = 0x340201EFCDAB8967;
    EXPECT_EQ(flip_order_for_endianness(absl::MakeUint128(high, low)),
              address.ip()->ipv6()->address());
    EXPECT_EQ(flip_order_for_endianness(absl::MakeUint128(high, low)),
              Utility::Ip6htonl(Utility::Ip6ntohl(address.ip()->ipv6()->address())));
  }
  {
    Address::Ipv6Instance address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff");
    EXPECT_EQ(absl::Uint128Max(), address.ip()->ipv6()->address());
    EXPECT_EQ(absl::Uint128Max(), Utility::Ip6ntohl(address.ip()->ipv6()->address()));
  }
  {
    TestRandomGenerator rand;
    absl::uint128 random_number = absl::MakeUint128(rand.random(), rand.random());
    EXPECT_EQ(random_number, Utility::Ip6htonl(Utility::Ip6ntohl(random_number)));
  }
}

TEST(ResolvedUdpSocketConfig, Warning) {
  Api::MockOsSysCalls os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);
  EXPECT_CALL(os_sys_calls, supportsUdpGro()).WillOnce(Return(false));
  EXPECT_LOG_CONTAINS(
      "warn", "GRO requested but not supported by the OS. Check OS config or disable prefer_gro.",
      ResolvedUdpSocketConfig resolved_config(envoy::config::core::v3::UdpSocketConfig(), true));
}

#if defined(__linux__)
TEST(PacketLoss, LossTest) {
  class ZeroTimeSource : public TimeSource {
  public:
    ZeroTimeSource() = default;
    ~ZeroTimeSource() override = default;

    SystemTime systemTime() override { return SystemTime(std::chrono::seconds(0)); }
    MonotonicTime monotonicTime() override { return MonotonicTime(std::chrono::seconds(0)); }
  };

  // Create and bind a UDP socket.
  auto version = TestEnvironment::getIpVersionsForTest()[0];
  auto kernel_version = version == Network::Address::IpVersion::v4 ? AF_INET : AF_INET6;
  int fd = socket(kernel_version, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
  ASSERT_NE(fd, 0);
  sockaddr_storage storage;
  auto& sin = reinterpret_cast<sockaddr_in&>(storage);
  sin.sin_family = kernel_version;
  sin.sin_port = 0;
  EXPECT_EQ(1,
            inet_pton(kernel_version, Network::Test::getLoopbackAddressUrlString(version).c_str(),
                      &sin.sin_addr));
  ASSERT_EQ(0, bind(fd, reinterpret_cast<sockaddr*>(&storage), sizeof(storage)));

  // Get the port.
  socklen_t storage_len = sizeof(storage);
  ASSERT_EQ(0, getsockname(fd, reinterpret_cast<sockaddr*>(&storage), &storage_len));

  // Set the buffer size artificially small.
  int receive_buffer_size = 1000;
  ASSERT_EQ(
      0, setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer_size, sizeof(receive_buffer_size)));

  // Send a packet.
  char buf[2048];
  memset(buf, 0, std::size(buf));
  EXPECT_EQ(std::size(buf), sendto(fd, buf, std::size(buf), 0,
                                   reinterpret_cast<sockaddr*>(&storage), sizeof(storage)));

  // Verify the packet is dropped.
  IoSocketHandleImpl handle(fd);
  auto address = Network::Test::getCanonicalLoopbackAddress(version);
  NiceMock<MockUdpPacketProcessor> processor;
  IoHandle::UdpSaveCmsgConfig udp_save_cmsg_config;
  ON_CALL(processor, saveCmsgConfig()).WillByDefault(ReturnRef(udp_save_cmsg_config));
  uint32_t packets_dropped = 0;
  UdpRecvMsgMethod recv_msg_method = UdpRecvMsgMethod::RecvMsg;
  if (Api::OsSysCallsSingleton::get().supportsMmsg()) {
    recv_msg_method = UdpRecvMsgMethod::RecvMmsg;
  }

  ZeroTimeSource time_source;
  uint32_t packets_read = 0;
  Utility::readFromSocket(handle, *address, processor, time_source, recv_msg_method,
                          &packets_dropped, &packets_read);
  EXPECT_EQ(1, packets_dropped);
  EXPECT_EQ(0, packets_read);

  // Send another packet.
  EXPECT_EQ(std::size(buf), sendto(fd, buf, std::size(buf), 0,
                                   reinterpret_cast<sockaddr*>(&storage), sizeof(storage)));

  // Make sure the drop count is now 2.
  Utility::readFromSocket(handle, *address, processor, time_source, recv_msg_method,
                          &packets_dropped, &packets_read);
  EXPECT_EQ(2, packets_dropped);
  EXPECT_EQ(0, packets_read);
}
#endif

#if defined(__linux__)
class ExecInNetnsTest : public testing::Test {
public:
  void SetUp() override {}

protected:
  std::string getCurrentNetns() const { return current_netns_; }

  int next_fd_{1};
  absl::flat_hash_map<int, const char*> fake_fd_map_;
  std::string current_netns_;
};

TEST_F(ExecInNetnsTest, Basic) {
  // Make the tests use mock syscalls.
  testing::StrictMock<Api::MockLinuxOsSysCalls> linux_os_syscalls;
  testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);
  TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_os_calls(&linux_os_syscalls);

  EXPECT_CALL(os_syscalls, close(_)).WillRepeatedly([this](int fd) -> Api::SysCallIntResult {
    EXPECT_THAT(fake_fd_map_, Contains(Key(fd)));
    fake_fd_map_.erase(fd);
    return {0, 0};
  });

  EXPECT_CALL(linux_os_syscalls, setns(_, Eq(CLONE_NEWNET)))
      .WillRepeatedly(([this](int fd, int) -> Api::SysCallIntResult {
        EXPECT_THAT(fake_fd_map_, Contains(Key(fd)));
        current_netns_ = fake_fd_map_[fd];
        return {0, 0};
      }));

  // Every time open() is called, we want to make up some fd and associate it with the "path" that
  // was provided.
  EXPECT_CALL(os_syscalls, open(_, O_RDONLY))
      .WillRepeatedly([this](const char* pathname, int) -> Api::SysCallIntResult {
        int fd = this->next_fd_++;
        fake_fd_map_[fd] = pathname;
        return {fd, 0};
      });

  // We expect no calls to "setns" at this point, so the string should be empty.
  EXPECT_EQ(getCurrentNetns(), "");

  // Now check basic functionality to ensure the function is called from a "different netns".
  std::function<std::string()> func = [&]() -> std::string { return getCurrentNetns(); };
  auto result = Utility::execInNetworkNamespace(func, "ns1");
  EXPECT_THAT(result, IsOkAndHolds("ns1"));

  // Make sure the netns reverted back to the netns the execInNetworkNamespace function was called
  // from. When the netns was noted before making the jump, it used the fd of the calling thread's
  // own namespace, "/proc/thread-self/ns/net" (not "/proc/self/ns/net", which is the main
  // thread's), and that is what would show up for the test.
  EXPECT_EQ(getCurrentNetns(), "/proc/thread-self/ns/net");

  // Try another netns.
  result = Utility::execInNetworkNamespace(func, "ns2");
  EXPECT_THAT(result, IsOkAndHolds("ns2"));

  // Make sure the netns reverted back.
  EXPECT_EQ(getCurrentNetns(), "/proc/thread-self/ns/net");
}

TEST_F(ExecInNetnsTest, RestoresOriginalNetnsWhenCallbackThrows) {
  // Make the tests use mock syscalls.
  testing::StrictMock<Api::MockLinuxOsSysCalls> linux_os_syscalls;
  testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);
  TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_os_calls(&linux_os_syscalls);

  testing::InSequence s;
  EXPECT_CALL(os_syscalls, open(testing::StrEq("/proc/thread-self/ns/net"), O_RDONLY))
      .WillOnce(Return(Api::SysCallIntResult{1337, 0}));
  EXPECT_CALL(os_syscalls, open(testing::StrEq("ns1"), O_RDONLY))
      .WillOnce(Return(Api::SysCallIntResult{1338, 0}));
  EXPECT_CALL(linux_os_syscalls, setns(1338, CLONE_NEWNET))
      .WillOnce(Return(Api::SysCallIntResult{0, 0}));
  // The original netns is restored before its fd is closed.
  EXPECT_CALL(linux_os_syscalls, setns(1337, CLONE_NEWNET))
      .WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(os_syscalls, close(1338)).WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(os_syscalls, close(1337)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  EXPECT_THROW_WITH_MESSAGE(std::ignore = Utility::execInNetworkNamespace(
                                []() -> int { throw EnvoyException("callback failed"); }, "ns1"),
                            EnvoyException, "callback failed");
}

TEST_F(ExecInNetnsTest, OpenFail) {
  // Make the tests use mock syscalls.
  testing::StrictMock<Api::MockLinuxOsSysCalls> linux_os_syscalls;
  testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);
  TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_os_calls(&linux_os_syscalls);

  // Open will always fail.
  EXPECT_CALL(os_syscalls, open(_, O_RDONLY))
      .WillRepeatedly([](const char*, int) -> Api::SysCallIntResult { return {-1, -1}; });

  // No other syscalls are expected.

  // Expecting failure.
  auto result = Utility::execInNetworkNamespace([]() -> int { return 0; }, "bleh");
  EXPECT_THAT(result, HasStatusMessage(testing::StartsWith("failed to open netns file")));
}

TEST_F(ExecInNetnsTest, SetnsFail) {
  // Make the tests use mock syscalls.
  testing::StrictMock<Api::MockLinuxOsSysCalls> linux_os_syscalls;
  testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);
  TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_os_calls(&linux_os_syscalls);

  testing::InSequence s;
  EXPECT_CALL(os_syscalls, open(testing::StrEq("/proc/thread-self/ns/net"), O_RDONLY))
      .WillOnce(Return(Api::SysCallIntResult{1337, 0}));
  EXPECT_CALL(os_syscalls, open(testing::StrEq("ns1"), O_RDONLY))
      .WillOnce(Return(Api::SysCallIntResult{1338, 0}));
  // The thread never left its netns, so there is nothing to restore.
  EXPECT_CALL(linux_os_syscalls, setns(1338, CLONE_NEWNET))
      .WillOnce(Return(Api::SysCallIntResult{-1, EPERM}));
  EXPECT_CALL(os_syscalls, close(1338)).WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(os_syscalls, close(1337)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  auto result = Utility::execInNetworkNamespace([]() -> int { return 0; }, "ns1");
  EXPECT_THAT(result, HasStatusMessage(testing::StartsWith("failed to set netns to ns1")));
}

// 0 is a valid file descriptor (e.g. when stdin is closed), so a namespace file opened as fd 0 must
// be entered and closed rather than rejected and leaked.
TEST_F(ExecInNetnsTest, NetnsOpenReturnsFdZero) {
  // Make the tests use mock syscalls.
  testing::StrictMock<Api::MockLinuxOsSysCalls> linux_os_syscalls;
  testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);
  TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_os_calls(&linux_os_syscalls);

  testing::InSequence s;
  EXPECT_CALL(os_syscalls, open(testing::StrEq("/proc/thread-self/ns/net"), O_RDONLY))
      .WillOnce(Return(Api::SysCallIntResult{1337, 0}));
  EXPECT_CALL(os_syscalls, open(testing::StrEq("ns1"), O_RDONLY))
      .WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(linux_os_syscalls, setns(0, CLONE_NEWNET))
      .WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(linux_os_syscalls, setns(1337, CLONE_NEWNET))
      .WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(os_syscalls, close(0)).WillOnce(Return(Api::SysCallIntResult{0, 0}));
  EXPECT_CALL(os_syscalls, close(1337)).WillOnce(Return(Api::SysCallIntResult{0, 0}));

  auto result = Utility::execInNetworkNamespace([]() -> int { return 42; }, "ns1");
  EXPECT_THAT(result, IsOkAndHolds(42));
}

TEST_F(ExecInNetnsTest, FailtoReturnToOriginalNetns) {
  EXPECT_DEATH(
      {
        // Make the tests use mock syscalls.
        testing::StrictMock<Api::MockLinuxOsSysCalls> linux_os_syscalls;
        testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
        TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);
        TestThreadsafeSingletonInjector<Api::LinuxOsSysCallsImpl> linux_os_calls(
            &linux_os_syscalls);

        EXPECT_CALL(os_syscalls, open(_, O_RDONLY))
            .WillRepeatedly([](const char*, int) -> Api::SysCallIntResult { return {1337, 0}; });
        EXPECT_CALL(os_syscalls, close(_)).WillRepeatedly([](int) -> Api::SysCallIntResult {
          return {0, 0};
        });

        // Succeed on the first network namespace syscall, which would jump to a different netns.
        // The second call, which would jump back to the original netns, should fail. This is an
        // unrecoverable error, so it should result in process death.
        EXPECT_CALL(linux_os_syscalls, setns(_, _))
            .WillOnce([](int, int) -> Api::SysCallIntResult { return {0, 0}; })
            .WillOnce([](int, int) -> Api::SysCallIntResult { return {-1, -1}; });

        auto _ = Utility::execInNetworkNamespace([]() -> int { return 0; }, "bleh");
      },
      "failed to restore original netns .*");
}

TEST_F(ExecInNetnsTest, ValidateNetworkNamespaceSuccess) {
  testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);

  EXPECT_CALL(os_syscalls, open(_, O_RDONLY))
      .WillOnce([](const char*, int) -> Api::SysCallIntResult { return {42, 0}; });
  EXPECT_CALL(os_syscalls, close(42)).WillOnce([](int) -> Api::SysCallIntResult { return {0, 0}; });

  EXPECT_TRUE(Utility::validateNetworkNamespace("/var/run/netns/ns1").ok());
}

TEST_F(ExecInNetnsTest, ValidateNetworkNamespaceOpenFail) {
  testing::StrictMock<Api::MockOsSysCalls> os_syscalls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_syscalls);

  // open() fails (e.g. the namespace does not exist). No close() is expected.
  EXPECT_CALL(os_syscalls, open(_, O_RDONLY))
      .WillOnce([](const char*, int) -> Api::SysCallIntResult { return {-1, -1}; });

  auto status = Utility::validateNetworkNamespace("/var/run/netns/does_not_exist");
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(status.message().starts_with("failed to open network namespace file"));
}
#endif

TEST(UtilityTest, ReadFromSocketRecvMmsgWithGroSegmentsAndSingletons) {
  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);
  ON_CALL(os_sys_calls, supportsMmsg()).WillByDefault(Return(true));
  ON_CALL(os_sys_calls, supportsUdpGro()).WillByDefault(Return(true));

  NiceMock<MockIoHandle> handle;
  auto local_address = std::make_shared<Address::Ipv4Instance>("127.0.0.1", 10001);
  auto peer_address = std::make_shared<Address::Ipv4Instance>("127.0.0.1", 20001);
  NiceMock<MockUdpPacketProcessor> processor;
  IoHandle::UdpSaveCmsgConfig save_cmsg_config;
  ON_CALL(processor, saveCmsgConfig()).WillByDefault(ReturnRef(save_cmsg_config));
  ON_CALL(processor, maxDatagramSize()).WillByDefault(Return(DEFAULT_UDP_MAX_DATAGRAM_SIZE));

  const std::string seg0(1000, 'a');
  const std::string seg1(1000, 'b');
  const std::string seg2(500, 'c');
  const std::string gro_train = seg0 + seg1 + seg2;
  const std::string singleton(400, 'd');

  EXPECT_CALL(handle, recvmmsg(_, 10001, _, _))
      .WillOnce([&](RawSliceArrays& slices, uint32_t, const IoHandle::UdpSaveCmsgConfig&,
                    IoHandle::RecvMsgOutput& output) -> Api::IoCallUint64Result {
        EXPECT_EQ(NUM_DATAGRAMS_PER_RECEIVE_WITH_GRO, slices.size());
        EXPECT_EQ(64u * 1024u, slices[0][0].len_);
        EXPECT_EQ(64u * 1024u, slices[1][0].len_);

        memcpy(slices[0][0].mem_, gro_train.data(), gro_train.size());
        output.msg_[0].msg_len_ = gro_train.size();
        output.msg_[0].gso_size_ = 1000;
        output.msg_[0].tos_ = 0x02;
        output.msg_[0].local_address_ = local_address;
        output.msg_[0].peer_address_ = peer_address;

        memcpy(slices[1][0].mem_, singleton.data(), singleton.size());
        output.msg_[1].msg_len_ = singleton.size();
        output.msg_[1].gso_size_ = 0;
        output.msg_[1].tos_ = 0x01;
        output.msg_[1].local_address_ = local_address;
        output.msg_[1].peer_address_ = peer_address;

        return {2, Api::IoError::none()};
      });

  std::vector<std::string> received_payloads;
  std::vector<uint8_t> received_tos;
  EXPECT_CALL(processor, processPacket(_, _, _, _, _, _))
      .Times(4)
      .WillRepeatedly([&](Address::InstanceConstSharedPtr, Address::InstanceConstSharedPtr,
                          Buffer::InstancePtr buffer, MonotonicTime, uint8_t tos,
                          Buffer::OwnedImpl) {
        EXPECT_EQ(1u, buffer->getRawSlices().size());
        received_payloads.push_back(buffer->toString());
        received_tos.push_back(tos);
      });

  class ZeroTimeSource : public TimeSource {
  public:
    SystemTime systemTime() override { return SystemTime(std::chrono::seconds(0)); }
    MonotonicTime monotonicTime() override { return MonotonicTime(std::chrono::seconds(0)); }
  };
  ZeroTimeSource time_source;
  uint32_t packets_dropped = 0;
  uint32_t num_packets_read = 0;
  auto result = Utility::readFromSocket(handle, *local_address, processor, time_source,
                                        UdpRecvMsgMethod::RecvMmsgWithGro, &packets_dropped,
                                        &num_packets_read);
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(4u, num_packets_read);
  EXPECT_THAT(received_payloads, testing::ElementsAre(seg0, seg1, seg2, singleton));
  EXPECT_THAT(received_tos, testing::ElementsAre(0x02, 0x02, 0x02, 0x01));
}

TEST(UtilityTest, ReadPacketsFromSocketSelectsRecvMmsgWithGroWhenGuardEnabled) {
  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);
  ON_CALL(os_sys_calls, supportsMmsg()).WillByDefault(Return(true));
  ON_CALL(os_sys_calls, supportsUdpGro()).WillByDefault(Return(true));

  auto local_address = std::make_shared<Address::Ipv4Instance>("127.0.0.1", 10001);
  NiceMock<MockUdpPacketProcessor> processor;
  IoHandle::UdpSaveCmsgConfig save_cmsg_config;
  ON_CALL(processor, saveCmsgConfig()).WillByDefault(ReturnRef(save_cmsg_config));
  ON_CALL(processor, maxDatagramSize()).WillByDefault(Return(DEFAULT_UDP_MAX_DATAGRAM_SIZE));
  ON_CALL(processor, numPacketsExpectedPerEventLoop()).WillByDefault(Return(16));

  class ZeroTimeSource : public TimeSource {
  public:
    SystemTime systemTime() override { return SystemTime(std::chrono::seconds(0)); }
    MonotonicTime monotonicTime() override { return MonotonicTime(std::chrono::seconds(0)); }
  };
  ZeroTimeSource time_source;

  // Default (udp_gro_with_recvmmsg = false): uses recvmsg with GRO.
  {
    NiceMock<MockIoHandle> handle;
    ON_CALL(handle, supportsUdpGro()).WillByDefault(Return(true));
    ON_CALL(handle, supportsMmsg()).WillByDefault(Return(true));
    EXPECT_CALL(handle, recvmmsg(_, _, _, _)).Times(0);
    EXPECT_CALL(handle, recvmsg(_, _, _, _, _))
        .WillOnce(Return(Api::IoCallUint64Result{0, IoSocketError::getIoSocketEagainError()}));
    uint32_t packets_dropped = 0;
    Utility::readPacketsFromSocket(handle, *local_address, processor, time_source,
                                   /*allow_gro=*/true, /*allow_mmsg=*/true, packets_dropped);
  }

  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.udp_gro_with_recvmmsg", "true"}});

  // Guard enabled + allow_gro + allow_mmsg: uses recvmmsg with GRO (64 KB buffers).
  {
    NiceMock<MockIoHandle> handle;
    ON_CALL(handle, supportsUdpGro()).WillByDefault(Return(true));
    ON_CALL(handle, supportsMmsg()).WillByDefault(Return(true));
    EXPECT_CALL(handle, recvmsg(_, _, _, _, _)).Times(0);
    EXPECT_CALL(handle, recvmmsg(_, _, _, _))
        .WillOnce([](RawSliceArrays& slices, uint32_t, const IoHandle::UdpSaveCmsgConfig&,
                     IoHandle::RecvMsgOutput&) -> Api::IoCallUint64Result {
          EXPECT_EQ(NUM_DATAGRAMS_PER_RECEIVE_WITH_GRO, slices.size());
          EXPECT_EQ(64u * 1024u, slices[0][0].len_);
          return {0, IoSocketError::getIoSocketEagainError()};
        });
    uint32_t packets_dropped = 0;
    Utility::readPacketsFromSocket(handle, *local_address, processor, time_source,
                                   /*allow_gro=*/true, /*allow_mmsg=*/true, packets_dropped);
  }

  // Guard enabled + allow_gro + allow_mmsg=false: stays on recvmsg with GRO.
  {
    NiceMock<MockIoHandle> handle;
    ON_CALL(handle, supportsUdpGro()).WillByDefault(Return(true));
    ON_CALL(handle, supportsMmsg()).WillByDefault(Return(true));
    EXPECT_CALL(handle, recvmmsg(_, _, _, _)).Times(0);
    EXPECT_CALL(handle, recvmsg(_, _, _, _, _))
        .WillOnce(Return(Api::IoCallUint64Result{0, IoSocketError::getIoSocketEagainError()}));
    uint32_t packets_dropped = 0;
    Utility::readPacketsFromSocket(handle, *local_address, processor, time_source,
                                   /*allow_gro=*/true, /*allow_mmsg=*/false, packets_dropped);
  }

  // Guard enabled + allow_gro=false + allow_mmsg: uses plain recvmmsg (maxDatagramSize buffers).
  {
    NiceMock<MockIoHandle> handle;
    ON_CALL(handle, supportsUdpGro()).WillByDefault(Return(true));
    ON_CALL(handle, supportsMmsg()).WillByDefault(Return(true));
    EXPECT_CALL(handle, recvmsg(_, _, _, _, _)).Times(0);
    EXPECT_CALL(handle, recvmmsg(_, _, _, _))
        .WillOnce([](RawSliceArrays& slices, uint32_t, const IoHandle::UdpSaveCmsgConfig&,
                     IoHandle::RecvMsgOutput&) -> Api::IoCallUint64Result {
          EXPECT_EQ(NUM_DATAGRAMS_PER_RECEIVE, slices.size());
          EXPECT_EQ(DEFAULT_UDP_MAX_DATAGRAM_SIZE, slices[0][0].len_);
          return {0, IoSocketError::getIoSocketEagainError()};
        });
    uint32_t packets_dropped = 0;
    Utility::readPacketsFromSocket(handle, *local_address, processor, time_source,
                                   /*allow_gro=*/false, /*allow_mmsg=*/true, packets_dropped);
  }
}

} // namespace
} // namespace Network
} // namespace Envoy
