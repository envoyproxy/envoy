#include "envoy/registry/registry.h"
#include "envoy/stream_info/uint32_accessor.h"

#include "source/common/common/utility.h"
#include "source/common/network/filter_state_dst_address.h"
#include "source/common/network/listener_filter_buffer_impl.h"
#include "source/common/network/utility.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stream_info/uint32_accessor_impl.h"
#include "source/extensions/filters/listener/original_dst/original_dst.h"

#include "test/mocks/network/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace OriginalDst {
namespace {

using testing::Return;
using testing::ReturnRef;

class OriginalDstTest : public testing::Test {
public:
  OriginalDstTest() : filter_(config_, envoy::config::core::v3::TrafficDirection::OUTBOUND) {
    EXPECT_CALL(cb_, socket()).WillRepeatedly(ReturnRef(socket_));
  }

  void expectInternalAddress() {
    EXPECT_CALL(socket_, addressType())
        .WillRepeatedly(Return(Network::Address::Type::EnvoyInternal));
    EXPECT_CALL(cb_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
    EXPECT_CALL(cb_, filterState()).Times(testing::AtLeast(1));
  }

  Stats::IsolatedStoreImpl store_;
  FilterConfigSharedPtr config_{std::make_shared<FilterConfig>(*store_.rootScope())};
  OriginalDstFilter filter_;
  Network::MockListenerFilterCallbacks cb_;
  Network::MockConnectionSocket socket_;
  envoy::config::core::v3::Metadata metadata_;
};

TEST_F(OriginalDstTest, Pipe) {
  EXPECT_EQ(0, filter_.maxReadBytes());
  EXPECT_CALL(socket_, addressType()).WillRepeatedly(Return(Network::Address::Type::Pipe));
  filter_.onAccept(cb_);
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());

  NiceMock<Network::MockIoHandle> io_handle;
  NiceMock<Event::MockDispatcher> dispatcher;
  Network::ListenerFilterBufferImpl buffer(
      io_handle, dispatcher, [](bool) {}, [](Network::ListenerFilterBuffer&) {}, false, 1);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_.onData(buffer));
}

TEST_F(OriginalDstTest, InternalNone) {
  expectInternalAddress();
  filter_.onAccept(cb_);
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
}

TEST_F(OriginalDstTest, InternalDynamicMetadata) {
  expectInternalAddress();
  TestUtility::loadFromYaml(R"EOF(
    filter_metadata:
      envoy.filters.listener.original_dst:
        local: 127.0.0.1:8080
  )EOF",
                            metadata_);
  filter_.onAccept(cb_);
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("127.0.0.1:8080", socket_.connectionInfoProvider().localAddress()->asString());
}

TEST_F(OriginalDstTest, InternalDynamicMetadataFailure) {
  expectInternalAddress();
  TestUtility::loadFromYaml(R"EOF(
    filter_metadata:
      envoy.filters.listener.original_dst:
        local: aaabb
  )EOF",
                            metadata_);
  filter_.onAccept(cb_);
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
}

TEST_F(OriginalDstTest, InternalFilterState) {
  expectInternalAddress();
  const auto local = Network::Utility::parseInternetAddressNoThrow("10.20.30.40", 456, false);
  const auto remote = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 8000, false);
  cb_.filter_state_.setData("envoy.filters.listener.original_dst.local_ip",
                            std::make_shared<Network::AddressObject>(local),
                            StreamInfo::FilterState::LifeSpan::Connection);
  cb_.filter_state_.setData("envoy.filters.listener.original_dst.remote_ip",
                            std::make_shared<Network::AddressObject>(remote),
                            StreamInfo::FilterState::LifeSpan::Connection);
  filter_.onAccept(cb_);
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ(local->asString(), socket_.connectionInfoProvider().localAddress()->asString());
  EXPECT_EQ(remote->asString(), socket_.connectionInfoProvider().remoteAddress()->asString());
}

TEST_F(OriginalDstTest, InternalFilterStateNullAddress) {
  expectInternalAddress();
  cb_.filter_state_.setData("envoy.filters.listener.original_dst.local_ip",
                            std::make_shared<Network::AddressObject>(nullptr),
                            StreamInfo::FilterState::LifeSpan::Connection);
  cb_.filter_state_.setData("envoy.filters.listener.original_dst.remote_ip",
                            std::make_shared<Network::AddressObject>(nullptr),
                            StreamInfo::FilterState::LifeSpan::Connection);
  filter_.onAccept(cb_);
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
}

// Returns a fixed lookup, so that a test chooses how the lookup found the original destination.
class FixedLookupOriginalDstFilter : public OriginalDstFilter {
public:
  FixedLookupOriginalDstFilter(const FilterConfigSharedPtr& config,
                               Network::Utility::OriginalDstLookup lookup)
      : OriginalDstFilter(config, envoy::config::core::v3::TrafficDirection::OUTBOUND),
        lookup_(std::move(lookup)) {}

  Network::Utility::OriginalDstLookup lookupOriginalDst(Network::Socket&) override {
    return lookup_;
  }

private:
  const Network::Utility::OriginalDstLookup lookup_;
};

class OriginalDstStatsTest : public OriginalDstTest {
public:
  OriginalDstStatsTest() {
    EXPECT_CALL(socket_, addressType()).WillRepeatedly(Return(Network::Address::Type::Ip));
    // On IP sockets the filter also looks for a local_port filter state object.
    EXPECT_CALL(cb_, filterState()).Times(testing::AnyNumber());
  }

  // Accepts an IP socket whose lookup returns the given result.
  void accept(Network::Utility::OriginalDstLookup lookup) {
    FixedLookupOriginalDstFilter filter(config_, std::move(lookup));
    EXPECT_EQ(Network::FilterStatus::Continue, filter.onAccept(cb_));
  }

  // Checks that only the named counter counted one lookup.
  void expectOnlyCounted(absl::string_view name) {
    for (absl::string_view counter : {"lookup_success", "lookup_transparent_fallback",
                                      "lookup_not_found", "lookup_not_supported", "lookup_error"}) {
      const Stats::CounterSharedPtr stat =
          TestUtility::findCounter(store_, absl::StrCat("original_dst.", counter));
      ASSERT_NE(nullptr, stat) << counter;
      EXPECT_EQ(counter == name ? 1 : 0, stat->value()) << counter;
    }
  }

  const Network::Address::InstanceConstSharedPtr original_dst_ =
      Network::Utility::parseInternetAddressNoThrow("10.20.30.40", 456, false);
};

TEST_F(OriginalDstStatsTest, LookupSuccess) {
  accept({original_dst_, 0, false});
  expectOnlyCounted("lookup_success");
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.20.30.40:456", socket_.connectionInfoProvider().localAddress()->asString());
}

TEST_F(OriginalDstStatsTest, LookupTransparentFallback) {
  accept({original_dst_, ENOENT, true});
  expectOnlyCounted("lookup_transparent_fallback");
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
}

TEST_F(OriginalDstStatsTest, LookupNotFound) {
  accept({nullptr, ENOENT, false});
  expectOnlyCounted("lookup_not_found");
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
}

TEST_F(OriginalDstStatsTest, LookupNotSupported) {
  accept({nullptr, ENOPROTOOPT, false});
  expectOnlyCounted("lookup_not_supported");
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
}

TEST_F(OriginalDstStatsTest, LookupError) {
  EXPECT_LOG_CONTAINS(
      "debug",
      absl::StrCat("original_dst: lookup failed with errno ", EINVAL, ": ", errorDetails(EINVAL)),
      accept({nullptr, EINVAL, false}));
  expectOnlyCounted("lookup_error");
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
}

// A lookup that returns an address that does not parse has no errno.
TEST_F(OriginalDstStatsTest, LookupErrorWithoutErrno) {
  EXPECT_LOG_CONTAINS("debug", "original_dst: lookup returned an address that could not be read",
                      accept({nullptr, 0, false}));
  expectOnlyCounted("lookup_error");
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
}

TEST_F(OriginalDstStatsTest, InternalAddressCountsNoLookup) {
  expectInternalAddress();
  filter_.onAccept(cb_);
  expectOnlyCounted("");
}

class OriginalDstIpTest : public testing::Test {
public:
  OriginalDstIpTest() {
    EXPECT_CALL(cb_, socket()).WillRepeatedly(ReturnRef(socket_));
    EXPECT_CALL(socket_, addressType()).WillRepeatedly(Return(Network::Address::Type::Ip));
  }

  void setLocalAddress(const std::string& ip, uint32_t port) {
    socket_.connectionInfoProvider().setLocalAddress(
        Network::Utility::parseInternetAddressNoThrow(ip, port, false));
  }

  void setLocalPort(uint32_t port) {
    cb_.filter_state_.setData("envoy.filters.listener.original_dst.local_port",
                              std::make_shared<StreamInfo::UInt32AccessorImpl>(port),
                              StreamInfo::FilterState::LifeSpan::Connection);
  }

  // Accepts the socket with a lookup that finds the given original destination, if any.
  void accept(Network::Address::InstanceConstSharedPtr original_dst = nullptr) {
    const int lookup_errno = original_dst == nullptr ? ENOENT : 0;
    FixedLookupOriginalDstFilter filter(config_, {std::move(original_dst), lookup_errno, false});
    EXPECT_EQ(Network::FilterStatus::Continue, filter.onAccept(cb_));
  }

  std::string localAddress() { return socket_.connectionInfoProvider().localAddress()->asString(); }

  Stats::IsolatedStoreImpl store_;
  FilterConfigSharedPtr config_{std::make_shared<FilterConfig>(*store_.rootScope())};
  NiceMock<Network::MockListenerFilterCallbacks> cb_;
  NiceMock<Network::MockConnectionSocket> socket_;
};

TEST_F(OriginalDstIpTest, NoOriginalDst) {
  setLocalAddress("10.0.0.1", 10443);
  accept();
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.1:10443", localAddress());
}

TEST_F(OriginalDstIpTest, OriginalDst) {
  setLocalAddress("10.0.0.1", 10443);
  accept(Network::Utility::parseInternetAddressNoThrow("10.0.0.2", 8080, false));
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.2:8080", localAddress());
}

TEST_F(OriginalDstIpTest, LocalPortFilterState) {
  setLocalAddress("10.0.0.1", 10443);
  setLocalPort(443);
  accept();
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.1:443", localAddress());
}

TEST_F(OriginalDstIpTest, LocalPortFilterStateIpv6) {
  setLocalAddress("2001:db8::1", 10443);
  setLocalPort(443);
  accept();
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("[2001:db8::1]:443", localAddress());
}

TEST_F(OriginalDstIpTest, LocalPortFilterStateAfterOriginalDst) {
  setLocalAddress("10.0.0.1", 10443);
  setLocalPort(443);
  accept(Network::Utility::parseInternetAddressNoThrow("10.0.0.2", 8080, false));
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.2:443", localAddress());
}

// A value stored by another factory is not range checked, so the filter checks it again.
TEST_F(OriginalDstIpTest, LocalPortFilterStateOutOfRange) {
  setLocalAddress("10.0.0.1", 10443);
  setLocalPort(65979);
  accept();
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.1:10443", localAddress());
}

TEST_F(OriginalDstIpTest, LocalPortFilterStateZero) {
  setLocalAddress("10.0.0.1", 10443);
  setLocalPort(0);
  accept();
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.1:10443", localAddress());
}

TEST_F(OriginalDstIpTest, LocalPortFilterStateSamePort) {
  setLocalAddress("10.0.0.1", 443);
  setLocalPort(443);
  accept();
  EXPECT_FALSE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.1:443", localAddress());
}

TEST_F(OriginalDstIpTest, LocalPortFilterStateSamePortAfterOriginalDst) {
  setLocalAddress("10.0.0.1", 10443);
  setLocalPort(443);
  accept(Network::Utility::parseInternetAddressNoThrow("10.0.0.2", 443, false));
  EXPECT_TRUE(socket_.connectionInfoProvider().localAddressRestored());
  EXPECT_EQ("10.0.0.2:443", localAddress());
}

TEST(OriginalDstLocalPortFactoryTest, CreateFromBytes) {
  auto* factory = Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
      "envoy.filters.listener.original_dst.local_port");
  ASSERT_NE(nullptr, factory);

  const auto object = factory->createFromBytes("443");
  ASSERT_NE(nullptr, object);
  const auto* port = dynamic_cast<const StreamInfo::UInt32Accessor*>(object.get());
  ASSERT_NE(nullptr, port);
  EXPECT_EQ(443U, port->value());

  const auto max_port = factory->createFromBytes("65535");
  ASSERT_NE(nullptr, max_port);
  EXPECT_EQ(65535U, dynamic_cast<const StreamInfo::UInt32Accessor*>(max_port.get())->value());
  EXPECT_EQ(nullptr, factory->createFromBytes("0"));
  EXPECT_EQ(nullptr, factory->createFromBytes("65536"));
  EXPECT_EQ(nullptr, factory->createFromBytes("https"));
  EXPECT_EQ(nullptr, factory->createFromBytes(""));
  EXPECT_EQ(nullptr, factory->createFromBytes("-1"));
  EXPECT_EQ(nullptr, factory->createFromBytes("443abc"));
}

} // namespace
} // namespace OriginalDst
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy
