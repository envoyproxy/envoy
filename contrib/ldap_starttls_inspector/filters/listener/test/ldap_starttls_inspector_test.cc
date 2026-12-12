#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/network/io_socket_error_impl.h"
#include "source/common/stats/isolated_store_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/network/io_handle.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/utility.h"

#include "contrib/envoy/extensions/filters/listener/ldap_starttls_inspector/v3alpha/ldap_starttls_inspector.pb.h"
#include "contrib/ldap_starttls_inspector/filters/listener/source/ldap_starttls_inspector.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Invoke;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace LdapStartTlsInspector {
namespace {

// LDAPMessage { messageID 1, ExtendedRequest { requestName [0] "1.3.6.1.4.1.1466.20037" } }.
std::string startTlsRequest() {
  const std::vector<uint8_t> bytes = {
      0x30, 0x1d,       // LDAPMessage SEQUENCE, 29 content bytes
      0x02, 0x01, 0x01, // messageID INTEGER, length 1, value 1
      0x77, 0x18,       // [APPLICATION 23] ExtendedRequest, 24 content bytes
      0x80, 0x16,       // requestName [0], 22 bytes
      '1',  '.',  '3',  '.', '6', '.', '1', '.', '4', '.', '1', '.', // OID text
      '1',  '4',  '6',  '6', '.', '2', '0', '0', '3', '7',
  };
  return std::string(bytes.begin(), bytes.end());
}

// The ExtendedResponse the filter must send back for messageID 1.
std::string startTlsResponse() {
  return std::string("\x30\x24"     // LDAPMessage SEQUENCE, 36 content bytes
                     "\x02\x01\x01" // messageID 1, echoed
                     "\x78\x1f"     // [APPLICATION 24] ExtendedResponse, 31 bytes
                     "\x0a\x01\x00" // resultCode ENUMERATED success(0)
                     "\x04\x00"     // matchedDN ""
                     "\x04\x00"     // diagnosticMessage ""
                     "\x8a\x16"     // responseName [10], 22 bytes
                     "1.3.6.1.4.1.1466.20037",
                     38);
}

// A simple BindRequest, messageID 1, version 3, empty name, empty simple password.
std::string bindRequest() {
  return std::string("\x30\x0c"     // LDAPMessage SEQUENCE, 12 content bytes
                     "\x02\x01\x01" // messageID 1
                     "\x60\x07"     // [APPLICATION 0] BindRequest, 7 bytes
                     "\x02\x01\x03" // version 3
                     "\x04\x00"     // name ""
                     "\x80\x00",    // authentication [0] simple, ""
                     14);
}

class LdapStartTlsInspectorTest : public testing::Test {
public:
  LdapStartTlsInspectorTest() {
    ON_CALL(cb_, socket()).WillByDefault(ReturnRef(socket_));
    ON_CALL(cb_, dispatcher()).WillByDefault(ReturnRef(dispatcher_));
    ON_CALL(socket_, ioHandle()).WillByDefault(ReturnRef(io_handle_));
    ON_CALL(io_handle_, close()).WillByDefault(Invoke([this]() -> Api::IoCallUint64Result {
      closed_ = true;
      return {0, Api::IoError::none()};
    }));
    // Capture what the filter writes to the socket.
    ON_CALL(io_handle_, write(_)).WillByDefault(Invoke([this](Buffer::Instance& buffer) {
      written_ += buffer.toString();
      const uint64_t size = buffer.length();
      buffer.drain(size);
      return Api::IoCallUint64Result(size, Api::IoError::none());
    }));
  }

  void init(const ProtoConfig& proto = ProtoConfig()) {
    cfg_ = std::make_shared<Config>(*stats_store_.rootScope(), proto);
    timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
    filter_ = std::make_unique<Filter>(cfg_);
    EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onAccept(cb_));
  }

  class MockListenerFilterBuffer : public Network::ListenerFilterBuffer {
  public:
    explicit MockListenerFilterBuffer(const std::string& data) : data_(data) { update(); }

    const Buffer::ConstRawSlice rawSlice() const override { return raw_slice_; }

    bool drain(uint64_t len) override {
      if (len > data_.size()) {
        return false;
      }
      data_.erase(0, len);
      update();
      return true;
    }

    void append(const std::string& more) {
      data_ += more;
      update();
    }

    const std::string& remaining() const { return data_; }

  private:
    void update() {
      raw_slice_.mem_ = data_.data();
      raw_slice_.len_ = data_.size();
    }

    std::string data_;
    Buffer::ConstRawSlice raw_slice_;
  };

protected:
  Stats::IsolatedStoreImpl stats_store_;
  ConfigSharedPtr cfg_;
  std::unique_ptr<Filter> filter_;
  NiceMock<Network::MockListenerFilterCallbacks> cb_;
  NiceMock<Network::MockConnectionSocket> socket_;
  NiceMock<Network::MockIoHandle> io_handle_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  Event::MockTimer* timer_{nullptr};
  std::string written_;
  bool closed_{false};
};

TEST_F(LdapStartTlsInspectorTest, ValidStartTls) {
  init();

  MockListenerFilterBuffer buffer(startTlsRequest());
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  // The response goes out, the request is consumed, and the connection stays open.
  EXPECT_EQ(startTlsResponse(), written_);
  EXPECT_EQ("", buffer.remaining());
  EXPECT_FALSE(closed_);
  EXPECT_EQ(1, cfg_->stats().starttls_requested_.value());
  EXPECT_EQ(0, cfg_->stats().starttls_not_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, EchoesMessageId) {
  init();

  // Same request with messageID 0x0102 (two content bytes).
  std::string request = startTlsRequest();
  request[1] = 0x1e;
  request.replace(2, 3, std::string("\x02\x02\x01\x02", 4));
  MockListenerFilterBuffer buffer(request);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  ASSERT_EQ(39, written_.size());
  EXPECT_EQ(std::string("\x02\x02\x01\x02", 4), written_.substr(2, 4));
}

TEST_F(LdapStartTlsInspectorTest, OnlyTheRequestIsDrained) {
  init();

  // A client that pipelines its ClientHello behind the request: the extra bytes stay for
  // the tls_inspector.
  const std::string client_hello_start("\x16\x03\x01", 3);
  MockListenerFilterBuffer buffer(startTlsRequest() + client_hello_start);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ(client_hello_start, buffer.remaining());
  EXPECT_EQ(startTlsResponse(), written_);
}

TEST_F(LdapStartTlsInspectorTest, FragmentedRequest) {
  init();

  const std::string full = startTlsRequest();
  // Deliver one byte at a time. Nothing is written or drained until the last byte arrives.
  MockListenerFilterBuffer buffer(full.substr(0, 1));
  for (size_t i = 1; i < full.size(); i++) {
    EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(buffer)) << "bytes=" << i;
    EXPECT_EQ("", written_);
    EXPECT_EQ(i, buffer.remaining().size());
    buffer.append(full.substr(i, 1));
  }
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ(startTlsResponse(), written_);
  EXPECT_EQ("", buffer.remaining());
  EXPECT_EQ(1, cfg_->stats().starttls_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, BindRequestIsLeftAlone) {
  init();

  MockListenerFilterBuffer buffer(bindRequest());
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ("", written_);
  EXPECT_EQ(bindRequest(), buffer.remaining());
  EXPECT_FALSE(closed_);
  EXPECT_EQ(1, cfg_->stats().starttls_not_requested_.value());
  EXPECT_EQ(0, cfg_->stats().starttls_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, NonLdapBytesAreLeftAlone) {
  init();

  // Start of a TLS ClientHello record, e.g. LDAPS.
  const std::string hello("\x16\x03\x01\x02\x00\x01\x00\x01\xfc", 9);
  MockListenerFilterBuffer buffer(hello);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ("", written_);
  EXPECT_EQ(hello, buffer.remaining());
  EXPECT_FALSE(closed_);
  EXPECT_EQ(1, cfg_->stats().starttls_not_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, OversizedLengthContinuesUntouched) {
  init();

  // SEQUENCE claiming 0x7fffffff content bytes.
  const std::string huge("\x30\x84\x7f\xff\xff\xff", 6);
  MockListenerFilterBuffer buffer(huge);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ("", written_);
  EXPECT_EQ(huge, buffer.remaining());
  EXPECT_FALSE(closed_);
  EXPECT_EQ(1, cfg_->stats().message_too_large_.value());
}

TEST_F(LdapStartTlsInspectorTest, MaxMessageSizeIsConfigurable) {
  ProtoConfig proto;
  proto.mutable_max_message_size()->set_value(32);
  init(proto);
  EXPECT_EQ(32, filter_->maxReadBytes());

  // 31 bytes fits.
  MockListenerFilterBuffer buffer(startTlsRequest());
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));
  EXPECT_EQ(1, cfg_->stats().starttls_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, StartTlsLargerThanMaxMessageSize) {
  // Envoy's validation rejects values below 32, so build the config directly.
  ProtoConfig proto;
  proto.mutable_max_message_size()->set_value(30);
  init(proto);

  MockListenerFilterBuffer buffer(startTlsRequest());
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));
  EXPECT_EQ("", written_);
  EXPECT_EQ(1, cfg_->stats().message_too_large_.value());
}

TEST_F(LdapStartTlsInspectorTest, DefaultMaxReadBytes) {
  init();
  EXPECT_EQ(Config::DEFAULT_MAX_MESSAGE_SIZE, filter_->maxReadBytes());
}

TEST_F(LdapStartTlsInspectorTest, MalformedBer) {
  init();

  // Indefinite length is not allowed in LDAP.
  const std::string indefinite("\x30\x80\x02\x01\x01\x77\x00\x00\x00", 9);
  MockListenerFilterBuffer buffer(indefinite);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ("", written_);
  EXPECT_EQ(indefinite, buffer.remaining());
  EXPECT_FALSE(closed_);
  EXPECT_EQ(1, cfg_->stats().protocol_error_.value());
}

TEST_F(LdapStartTlsInspectorTest, MalformedMessageIdIsNotAnswered) {
  init();

  // StartTLS request with the messageID tagged as an OCTET STRING.
  std::string request = startTlsRequest();
  request[2] = 0x04;
  MockListenerFilterBuffer buffer(request);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ("", written_);
  EXPECT_EQ(request, buffer.remaining());
  EXPECT_EQ(1, cfg_->stats().protocol_error_.value());
}

TEST_F(LdapStartTlsInspectorTest, TruncatedLongFormLengthWaits) {
  init();

  // Long form length announcing 2 octets, only one has arrived.
  MockListenerFilterBuffer buffer(std::string("\x30\x82\x00", 3));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(buffer));
  EXPECT_EQ("", written_);
  EXPECT_FALSE(closed_);
}

TEST_F(LdapStartTlsInspectorTest, LongFormLengthOnOuterSequence) {
  init();

  // 0x81 0x1d is a long form encoding of 29.
  std::string request = startTlsRequest();
  request.replace(1, 1, std::string("\x81\x1d", 2));
  MockListenerFilterBuffer buffer(request);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ(startTlsResponse(), written_);
  EXPECT_EQ("", buffer.remaining());
}

TEST_F(LdapStartTlsInspectorTest, LongFormMessageIdLength) {
  init();

  // 0x81 0x01 is a long form encoding of the messageID length 1.
  std::string request = startTlsRequest();
  request[1] = 0x1e;
  request.replace(3, 1, std::string("\x81\x01", 2));
  MockListenerFilterBuffer buffer(request);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  // The messageID is echoed as received.
  ASSERT_EQ(39, written_.size());
  EXPECT_EQ(std::string("\x02\x81\x01\x01", 4), written_.substr(2, 4));
  EXPECT_EQ("", buffer.remaining());
  EXPECT_EQ(1, cfg_->stats().starttls_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, LongFormRequestNameLength) {
  init();

  // 0x81 0x16 is a long form encoding of the requestName length 22.
  std::string request = startTlsRequest();
  request[1] = 0x1e;
  request[6] = 0x19;
  request.replace(8, 1, std::string("\x81\x16", 2));
  MockListenerFilterBuffer buffer(request);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ(startTlsResponse(), written_);
  EXPECT_EQ("", buffer.remaining());
  EXPECT_EQ(1, cfg_->stats().starttls_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, CriticalControlIsRejected) {
  init();

  // [0] Controls with one Control { controlType "1.2.3", criticality TRUE }.
  std::string request = startTlsRequest();
  request.append(std::string("\xa0\x0c\x30\x0a\x04\x05\x31\x2e\x32\x2e\x33\x01\x01\xff", 14));
  request[1] = static_cast<char>(request.size() - 2);
  MockListenerFilterBuffer buffer(request);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  // unavailableCriticalExtension(12), and the request is consumed without starting TLS.
  EXPECT_EQ(std::string("\x30\x0c\x02\x01\x01\x78\x07\x0a\x01\x0c\x04\x00\x04\x00", 14), written_);
  EXPECT_EQ("", buffer.remaining());
  EXPECT_FALSE(closed_);
  EXPECT_EQ(1, cfg_->stats().critical_control_rejected_.value());
  EXPECT_EQ(0, cfg_->stats().starttls_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, NonCriticalControlIsIgnored) {
  init();

  // Same control with criticality FALSE.
  std::string request = startTlsRequest();
  request.append(std::string("\xa0\x0c\x30\x0a\x04\x05\x31\x2e\x32\x2e\x33\x01\x01\x00", 14));
  request[1] = static_cast<char>(request.size() - 2);
  MockListenerFilterBuffer buffer(request);
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));

  EXPECT_EQ(startTlsResponse(), written_);
  EXPECT_EQ("", buffer.remaining());
  EXPECT_EQ(1, cfg_->stats().starttls_requested_.value());
  EXPECT_EQ(0, cfg_->stats().critical_control_rejected_.value());
}

TEST_F(LdapStartTlsInspectorTest, WriteFailureClosesSocket) {
  init();
  ON_CALL(io_handle_, write(_)).WillByDefault(Invoke([](Buffer::Instance&) {
    return Api::IoCallUint64Result(0, Network::IoSocketError::getIoSocketEagainError());
  }));

  MockListenerFilterBuffer buffer(startTlsRequest());
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(buffer));

  EXPECT_TRUE(closed_);
  EXPECT_EQ(1, cfg_->stats().write_failed_.value());
  EXPECT_EQ(0, cfg_->stats().starttls_requested_.value());
}

TEST_F(LdapStartTlsInspectorTest, PartialWriteClosesSocket) {
  init();
  ON_CALL(io_handle_, write(_)).WillByDefault(Invoke([](Buffer::Instance&) {
    return Api::IoCallUint64Result(10, Api::IoError::none());
  }));

  MockListenerFilterBuffer buffer(startTlsRequest());
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(buffer));

  EXPECT_TRUE(closed_);
  EXPECT_EQ(1, cfg_->stats().write_failed_.value());
}

TEST_F(LdapStartTlsInspectorTest, TimeoutClosesSocket) {
  init();
  EXPECT_FALSE(closed_);

  // The listener filter manager has to hear about the failure, the socket is gone.
  EXPECT_CALL(cb_, continueFilterChain(false));
  timer_->invokeCallback();

  EXPECT_TRUE(closed_);
  EXPECT_EQ(1, cfg_->stats().message_timeout_.value());
}

TEST_F(LdapStartTlsInspectorTest, TimeoutIsCancelledOnceDone) {
  init();

  MockListenerFilterBuffer buffer(bindRequest());
  EXPECT_CALL(*timer_, disableTimer());
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(buffer));
  EXPECT_FALSE(closed_);
}

TEST_F(LdapStartTlsInspectorTest, DefaultTimeoutIsTenSeconds) {
  cfg_ = std::make_shared<Config>(*stats_store_.rootScope(), ProtoConfig());
  EXPECT_EQ(std::chrono::milliseconds(10000), cfg_->timeout());

  ProtoConfig proto;
  proto.mutable_timeout()->set_seconds(3);
  EXPECT_EQ(std::chrono::milliseconds(3000), Config(*stats_store_.rootScope(), proto).timeout());
}

} // namespace
} // namespace LdapStartTlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy
