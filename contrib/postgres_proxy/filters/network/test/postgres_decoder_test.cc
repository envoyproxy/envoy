#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>

#include "contrib/postgres_proxy/filters/network/source/postgres_decoder.h"
#include "contrib/postgres_proxy/filters/network/test/postgres_test_utils.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace PostgresProxy {

using namespace std::literals::string_literals;

class DecoderCallbacksMock : public DecoderCallbacks {
public:
  MOCK_METHOD(void, incMessagesBackend, (), (override));
  MOCK_METHOD(void, incMessagesFrontend, (), (override));
  MOCK_METHOD(void, incMessagesUnknown, (), (override));
  MOCK_METHOD(void, incSessionsEncrypted, (), (override));
  MOCK_METHOD(void, incSessionsUnencrypted, (), (override));
  MOCK_METHOD(void, incStatements, (StatementType), (override));
  MOCK_METHOD(void, incTransactions, (), (override));
  MOCK_METHOD(void, incTransactionsCommit, (), (override));
  MOCK_METHOD(void, incTransactionsRollback, (), (override));
  MOCK_METHOD(void, incNotices, (NoticeType), (override));
  MOCK_METHOD(void, incErrors, (ErrorType), (override));
  MOCK_METHOD(void, processQuery, (const std::string&), (override));
  MOCK_METHOD(bool, authorizationEnabled, (), (const, override));
  MOCK_METHOD(bool, authorizationEnforced, (), (const, override));
  MOCK_METHOD(bool, authorizeStartup, (StartupPacketType), (override));
  MOCK_METHOD(void, rejectInvalidStartup, (), (override));
  MOCK_METHOD(void, rejectEncryptionNegotiation, (absl::string_view), (override));
  MOCK_METHOD(void, declineGSSEncryption, (), (override));
  MOCK_METHOD(bool, onSSLRequest, (), (override));
  MOCK_METHOD(bool, shouldEncryptUpstream, (), (const));
  MOCK_METHOD(void, sendUpstream, (Buffer::Instance&));
  MOCK_METHOD(bool, encryptUpstream, (bool, Buffer::Instance&));
  MOCK_METHOD(bool, verifyDownstreamSSL, (), (override));
  MOCK_METHOD(bool, shouldPassthroughSSL, (), (const, override));
};

// Define fixture class with decoder and mock callbacks.
class PostgresProxyDecoderTestBase {
public:
  PostgresProxyDecoderTestBase() {
    ON_CALL(callbacks_, verifyDownstreamSSL()).WillByDefault(testing::Return(true));
    decoder_ = std::make_unique<DecoderImpl>(&callbacks_);
    decoder_->initialize();
    decoder_->state(DecoderImpl::State::InSyncState);
  }

protected:
  ::testing::NiceMock<DecoderCallbacksMock> callbacks_;
  std::unique_ptr<DecoderImpl> decoder_;

  // fields often used
  Buffer::OwnedImpl data_;
  char buf_[256]{};
  std::string payload_;
};

class PostgresProxyDecoderTest : public PostgresProxyDecoderTestBase, public ::testing::Test {};

// Class is used for parameterized tests for frontend messages.
class PostgresProxyFrontendDecoderTest : public PostgresProxyDecoderTestBase,
                                         public ::testing::TestWithParam<std::string> {};

// Class is used for parameterized tests for encrypted messages.
class PostgresProxyFrontendEncrDecoderTest : public PostgresProxyDecoderTestBase,
                                             public ::testing::TestWithParam<uint32_t> {};

// Class is used for parameterized tests for backend messages.
class PostgresProxyBackendDecoderTest : public PostgresProxyDecoderTestBase,
                                        public ::testing::TestWithParam<std::string> {};

class PostgresProxyBackendStatementTest
    : public PostgresProxyDecoderTestBase,
      public ::testing::TestWithParam<std::pair<std::string, bool>> {};

class PostgresProxyErrorTest
    : public PostgresProxyDecoderTestBase,
      public ::testing::TestWithParam<std::tuple<std::string, DecoderCallbacks::ErrorType>> {};

class PostgresProxyNoticeTest
    : public PostgresProxyDecoderTestBase,
      public ::testing::TestWithParam<std::tuple<std::string, DecoderCallbacks::NoticeType>> {};

// Test processing the startup message from a client.
// For historical reasons, the first message does not include
// command (first byte). It starts with length. The startup
// message contains the protocol version. After processing the
// startup message the server should start using message format
// with command as 1st byte.
TEST_F(PostgresProxyDecoderTest, StartupMessage) {
  decoder_->state(DecoderImpl::State::InitState);

  buf_[0] = '\0';
  // Startup message has the following structure:
  // Length (4 bytes) - payload and length field
  // version (4 bytes)
  // Attributes: key/value pairs separated by '\0'
  data_.writeBEInt<uint32_t>(53);
  // Add version code
  data_.writeBEInt<uint32_t>(0x00030000);
  // user-postgres key-pair
  data_.add("user"); // 4 bytes
  data_.add(buf_, 1);
  data_.add("postgres"); // 8 bytes
  data_.add(buf_, 1);
  // database-test-db key-pair
  data_.add("database"); // 8 bytes
  data_.add(buf_, 1);
  data_.add("testdb"); // 6 bytes
  data_.add(buf_, 1);
  // Some other attribute
  data_.add("attribute"); // 9 bytes
  data_.add(buf_, 1);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::NeedMoreStartupData);
  data_.add("blah"); // 4 bytes
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::NeedMoreStartupData);
  data_.add(buf_, 1);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(data_.length(), 0);
  // Decoder should move to InSyncState
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  // Verify parsing attributes
  ASSERT_THAT(decoder_->getAttributes().at("user"), "postgres");
  ASSERT_THAT(decoder_->getAttributes().at("database"), "testdb");
  // This attribute should not be found
  ASSERT_THAT(decoder_->getAttributes().find("no"), decoder_->getAttributes().end());
}

TEST_F(PostgresProxyDecoderTest, AuthorizesBeforeUpstreamSSL) {
  decoder_->state(DecoderImpl::State::InitState);
  ON_CALL(callbacks_, authorizationEnabled()).WillByDefault(testing::Return(true));
  const std::string attributes = "user\0postgres\0database\0testdb\0\0"s;
  data_.writeBEInt<uint32_t>(8 + attributes.size());
  data_.writeBEInt<uint32_t>(0x00030000);
  data_.add(attributes);
  testing::InSequence s;
  EXPECT_CALL(callbacks_, verifyDownstreamSSL()).WillOnce(testing::Return(true));
  EXPECT_CALL(callbacks_, authorizeStartup(DecoderCallbacks::StartupPacketType::StartupMessage))
      .WillOnce(testing::InvokeWithoutArgs([this]() {
        EXPECT_THAT(decoder_->getAttributes().at("user"), "postgres");
        EXPECT_THAT(decoder_->getAttributes().at("database"), "testdb");
        return true;
      }));
  EXPECT_CALL(callbacks_, shouldEncryptUpstream()).WillOnce(testing::Return(true));
  EXPECT_CALL(callbacks_, sendUpstream(testing::_));
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::Stopped);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::NegotiatingUpstreamSSL);
  EXPECT_EQ(decoder_->getAttributes().at("user"), "postgres");
  EXPECT_EQ(decoder_->getAttributes().at("database"), "testdb");
}

TEST_F(PostgresProxyDecoderTest, StartupPreservesFollowingMessage) {
  decoder_->state(DecoderImpl::State::InitState);
  createInitialPostgresRequest(data_);
  Buffer::OwnedImpl query;
  createPostgresMsg(query, "Q", "SELECT 1");
  data_.add(query);

  ASSERT_EQ(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  EXPECT_EQ(data_.toString(), query.toString());
  EXPECT_CALL(callbacks_, processQuery(testing::_));
  ASSERT_EQ(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  EXPECT_EQ(data_.length(), 0);
}

TEST_F(PostgresProxyDecoderTest, RejectedStartupStopDecoding) {
  decoder_->state(DecoderImpl::State::InitState);
  ON_CALL(callbacks_, authorizationEnabled()).WillByDefault(testing::Return(true));
  const std::string attributes = "user\0postgres\0\0"s;
  data_.writeBEInt<uint32_t>(8 + attributes.size());
  data_.writeBEInt<uint32_t>(0x00030000);
  data_.add(attributes);
  EXPECT_CALL(callbacks_, authorizeStartup(DecoderCallbacks::StartupPacketType::StartupMessage))
      .WillOnce(testing::Return(false));
  EXPECT_CALL(callbacks_, shouldEncryptUpstream()).Times(0);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::Stopped);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::RejectedState);
  data_.add("more data");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::Stopped);
  ASSERT_THAT(data_.length(), 0);
}

// Test verifies that when Startup message does not carry
// "database" attribute, it is derived from "user".
TEST_F(PostgresProxyDecoderTest, StartupMessageNoAttr) {
  decoder_->state(DecoderImpl::State::InitState);

  createInitialPostgresRequest(data_);

  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  // Verify parsing attributes
  ASSERT_THAT(decoder_->getAttributes().at("user"), "postgres");
  ASSERT_THAT(decoder_->getAttributes().at("database"), "postgres");
  // This attribute should not be found
  ASSERT_THAT(decoder_->getAttributes().find("no"), decoder_->getAttributes().end());
}

TEST_F(PostgresProxyDecoderTest, PreservesStartupNamesWithoutRbac) {
  decoder_->state(DecoderImpl::State::InitState);
  const std::string user(64, 'u');
  const std::string database(64, 'd');
  const std::string attributes = "user\0"s + user + "\0database\0"s + database + "\0\0"s;
  data_.writeBEInt<uint32_t>(8 + attributes.size());
  data_.writeBEInt<uint32_t>(Postgres::Protocol::POSTGRES_PROTOCOL_VERSION_30);
  data_.add(attributes);

  EXPECT_CALL(callbacks_, authorizeStartup(testing::_)).Times(0);
  EXPECT_EQ(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  EXPECT_EQ(decoder_->getAttributes().at("user"), user);
  EXPECT_EQ(decoder_->getAttributes().at("database"), database);
}

TEST_F(PostgresProxyDecoderTest, InvalidStartupMessage) {
  decoder_->state(DecoderImpl::State::InitState);

  // Create a bogus message with incorrect syntax.
  // Length is 10 bytes.
  data_.writeBEInt<uint32_t>(10);
  for (auto i = 0; i < 6; i++) {
    data_.writeBEInt<uint8_t>(i);
  }

  // Decoder should move to OutOfSync state.
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::OutOfSyncState);
  ASSERT_THAT(data_.length(), 0);

  // All-zeros message.
  data_.writeBEInt<uint32_t>(0);
  for (auto i = 0; i < 6; i++) {
    data_.writeBEInt<uint8_t>(0);
  }

  // Decoder should move to OutOfSync state.
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::OutOfSyncState);
  ASSERT_THAT(data_.length(), 0);
}

// Test that decoder does not crash when it receives
// random data in InitState.
TEST_F(PostgresProxyDecoderTest, StartupMessageRandomData) {
  srand(time(nullptr));
  for (auto i = 0; i < 10000; i++) {
    decoder_->state(DecoderImpl::State::InSyncState);
    // Generate random length.
    uint32_t len = rand() % 20000;
    // Now fill the buffer with random data.
    for (uint32_t j = 0; j < len; j++) {
      data_.writeBEInt<uint32_t>(rand() % 1024);
      uint8_t data = static_cast<uint8_t>(rand() % 256);
      data_.writeBEInt<uint8_t>(data);
    }
    // Feed the buffer to the decoder. It should not crash.
    decoder_->onData(data_, true);

    // Reset the buffer for the next iteration.
    data_.drain(data_.length());
  }
}

//  Test processing messages which map 1:1 with buffer.
//  The buffer contains just a single entire message and
//  nothing more.
TEST_F(PostgresProxyDecoderTest, ReadingBufferSingleMessages) {
  decoder_->state(DecoderImpl::State::InSyncState);
  // Feed empty buffer - should not crash.
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::NeedMoreData);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);

  // Put one byte. This is not enough to parse the message and that byte
  // should stay in the buffer.
  data_.add("H");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::NeedMoreData);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 1);

  // Add length of 4 bytes. It would mean completely empty message.
  // but it should be consumed.
  data_.writeBEInt<uint32_t>(4);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  // Create a message with 5 additional bytes.
  data_.add("d");
  // Add length.
  data_.writeBEInt<uint32_t>(9); // 4 bytes of length field + 5 of data.
  data_.add(buf_, 5);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(data_.length(), 0);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

// Test simulates situation when decoder is called with incomplete message.
// The message should not be processed until the buffer is filled
// with missing bytes.
TEST_F(PostgresProxyDecoderTest, ReadingBufferLargeMessages) {
  decoder_->state(DecoderImpl::State::InSyncState);
  // Fill the buffer with message of 100 bytes long
  // but the buffer contains only 98 bytes.
  // It should not be processed.
  data_.add("d");
  // Add length.
  data_.writeBEInt<uint32_t>(100); // This also includes length field
  data_.add(buf_, 94);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::NeedMoreData);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  // The buffer contains command (1 byte), length (4 bytes) and 94 bytes of message.
  ASSERT_THAT(data_.length(), 99);

  // Add 2 missing bytes and feed again to decoder.
  data_.add("AB");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);
}

// Test simulates situation when a buffer contains more than one
// message. Call to the decoder should consume only one message
// at a time and only when the buffer contains the entire message.
TEST_F(PostgresProxyDecoderTest, TwoMessagesInOneBuffer) {
  decoder_->state(DecoderImpl::State::InSyncState);
  // Create the first message of 50 bytes long (+1 for command).
  data_.add("d");
  // Add length.
  data_.writeBEInt<uint32_t>(50);
  data_.add(buf_, 46);

  // Create the second message of 50 + 46 bytes (+1 for command).
  data_.add("d");
  // Add length.
  data_.writeBEInt<uint32_t>(96);
  data_.add(buf_, 46);
  data_.add(buf_, 46);

  // The buffer contains two messaged:
  // 1st: command (1 byte), length (4 bytes), 46 bytes of data
  // 2nd: command (1 byte), length (4 bytes), 92 bytes of data
  ASSERT_THAT(data_.length(), 148);
  // Process the first message.
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 97);
  // Process the second message.
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);
}

TEST_F(PostgresProxyDecoderTest, Unknown) {
  decoder_->state(DecoderImpl::State::InSyncState);
  // Create invalid message. The first byte is invalid "="
  // Message must be at least 5 bytes to be parsed.
  EXPECT_CALL(callbacks_, incMessagesUnknown());
  createPostgresMsg(data_, "=", "some not important string which will be ignored anyways");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(data_.length(), 0);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

// Test verifies that decoder goes into OutOfSyncState when
// it encounters a message with wrong syntax.
TEST_F(PostgresProxyDecoderTest, IncorrectMessages) {
  decoder_->state(DecoderImpl::State::InSyncState);

  // Create incorrect message. Message syntax is
  // 1 byte type ('f'), 4 bytes of length and zero terminated string.
  data_.add("f");
  data_.writeBEInt<uint32_t>(8);
  // Do not write terminating zero for the string.
  data_.add("test");

  // The decoder will indicate that is is ready for more data, but
  // will enter OutOfSyncState.
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::OutOfSyncState);
}

// The length field of a message includes itself. Test verifies that decoder goes
// into OutOfSyncState when the length is smaller than that, instead of waiting for
// more data.
TEST_F(PostgresProxyDecoderTest, MessageLengthTooSmall) {
  for (const bool frontend : {true, false}) {
    for (uint32_t length = 0; length < 4; length++) {
      decoder_->state(DecoderImpl::State::InSyncState);
      data_.add("d");
      data_.writeBEInt<uint32_t>(length);
      data_.add("test");

      ASSERT_THAT(decoder_->onData(data_, frontend), Decoder::Result::ReadyForNext);
      ASSERT_THAT(decoder_->state(), DecoderImpl::State::OutOfSyncState);
      ASSERT_THAT(data_.length(), 0);
    }
  }
}

// Test if frontend command calls incMessagesFrontend() method.
TEST_F(PostgresProxyFrontendDecoderTest, FrontendInc) {
  decoder_->state(DecoderImpl::State::InSyncState);
  EXPECT_CALL(callbacks_, incMessagesFrontend());
  createPostgresMsg(data_, "f", "some text");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);

  // Make sure that decoder releases memory used during message processing.
  ASSERT_TRUE(decoder_->getMessage().empty());
}

// Test if X message triggers incRollback and sets proper state in transaction.
TEST_F(PostgresProxyFrontendDecoderTest, TerminateMessage) {
  decoder_->state(DecoderImpl::State::InSyncState);
  // Set decoder state NOT to be in_transaction.
  decoder_->getSession().setInTransaction(false);
  EXPECT_CALL(callbacks_, incTransactionsRollback()).Times(0);
  createPostgresMsg(data_, "X");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);

  // Now set the decoder to be in_transaction state.
  decoder_->getSession().setInTransaction(true);
  EXPECT_CALL(callbacks_, incTransactionsRollback());
  createPostgresMsg(data_, "X");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_FALSE(decoder_->getSession().inTransaction());
}

// Query message should invoke filter's callback message
TEST_F(PostgresProxyFrontendDecoderTest, QueryMessage) {
  EXPECT_CALL(callbacks_, processQuery);
  createPostgresMsg(data_, "Q", "SELECT * FROM whatever;");
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

// Parse message has optional Query name which may be in front of actual
// query statement. This test verifies that both formats are processed
// correctly.
TEST_F(PostgresProxyFrontendDecoderTest, ParseMessage) {
  std::string query = "SELECT * FROM whatever;";
  std::string query_name, query_params;

  // Should be called twice with the same query.
  EXPECT_CALL(callbacks_, processQuery(query)).Times(2);

  // Set params to be zero.
  query_params.reserve(2);
  query_params += '\0';
  query_params += '\0';

  // Message without optional query name.
  query_name.reserve(1);
  query_name += '\0';
  createPostgresMsg(data_, "P", query_name + query + query_params);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);

  // Message with optional name query_name
  query_name.clear();
  query_name.reserve(5);
  query_name += "P0_8";
  query_name += '\0';
  createPostgresMsg(data_, "P", query_name + query + query_params);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

// Test if backend command calls incMessagesBackend()) method.
TEST_F(PostgresProxyBackendDecoderTest, BackendInc) {
  EXPECT_CALL(callbacks_, incMessagesBackend());
  createPostgresMsg(data_, "I");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

// Test parsing backend messages.
// The parser should react only to the first word until the space.
TEST_F(PostgresProxyBackendDecoderTest, ParseStatement) {
  // Payload contains a space after the keyword
  // Rollback counter should be bumped up.
  EXPECT_CALL(callbacks_, incTransactionsRollback());
  createPostgresMsg(data_, "C", "ROLLBACK 123");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  data_.drain(data_.length());

  // Now try just keyword without a space at the end.
  EXPECT_CALL(callbacks_, incTransactionsRollback());
  createPostgresMsg(data_, "C", "ROLLBACK");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  data_.drain(data_.length());

  // Partial message should be ignored.
  EXPECT_CALL(callbacks_, incTransactionsRollback()).Times(0);
  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Other));
  createPostgresMsg(data_, "C", "ROLL");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  data_.drain(data_.length());

  // Keyword without a space  should be ignored.
  EXPECT_CALL(callbacks_, incTransactionsRollback()).Times(0);
  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Other));
  createPostgresMsg(data_, "C", "ROLLBACK123");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  data_.drain(data_.length());
}

// Test Backend messages and make sure that they
// trigger proper stats updates.
TEST_F(PostgresProxyDecoderTest, Backend) {
  decoder_->state(DecoderImpl::State::InSyncState);
  // C message
  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Other));
  createPostgresMsg(data_, "C", "BEGIN 123");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);
  ASSERT_TRUE(decoder_->getSession().inTransaction());

  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Other));
  createPostgresMsg(data_, "C", "START TR");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Other));
  EXPECT_CALL(callbacks_, incTransactionsCommit());
  createPostgresMsg(data_, "C", "COMMIT");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Select));
  EXPECT_CALL(callbacks_, incTransactionsCommit());
  createPostgresMsg(data_, "C", "SELECT");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Other));
  EXPECT_CALL(callbacks_, incTransactionsRollback());
  createPostgresMsg(data_, "C", "ROLLBACK");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Insert));
  EXPECT_CALL(callbacks_, incTransactionsCommit());
  createPostgresMsg(data_, "C", "INSERT 1");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Update));
  EXPECT_CALL(callbacks_, incTransactionsCommit());
  createPostgresMsg(data_, "C", "UPDATE 123");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);

  EXPECT_CALL(callbacks_, incStatements(DecoderCallbacks::StatementType::Delete));
  EXPECT_CALL(callbacks_, incTransactionsCommit());
  createPostgresMsg(data_, "C", "DELETE 88");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  ASSERT_THAT(data_.length(), 0);
}

// Test checks deep inspection of the R message.
// During login/authentication phase client and server exchange
// multiple R messages. Only payload with length is 8 and
// payload with uint32 number equal to 0 indicates
// successful authentication.
TEST_F(PostgresProxyBackendDecoderTest, AuthenticationMsg) {
  // Create authentication message which does not
  // mean that authentication was OK. The number of
  // sessions must not be increased.
  EXPECT_CALL(callbacks_, incSessionsUnencrypted()).Times(0);
  createPostgresMsg(data_, "R", "blah blah");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  data_.drain(data_.length());

  // Create the correct payload which means that
  // authentication completed successfully.
  EXPECT_CALL(callbacks_, incSessionsUnencrypted());
  data_.add("R");
  // Add length.
  data_.writeBEInt<uint32_t>(8);
  // Add 4-byte code.
  data_.writeBEInt<uint32_t>(0);
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
  data_.drain(data_.length());
}

// Test check parsing of E message. The message
// indicates error.
TEST_P(PostgresProxyErrorTest, ParseErrorMsgs) {
  EXPECT_CALL(callbacks_, incErrors(std::get<1>(GetParam())));
  createPostgresMsg(data_, "E", std::get<0>(GetParam()));
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

INSTANTIATE_TEST_SUITE_P(
    PostgresProxyErrorTestSuite, PostgresProxyErrorTest,
    ::testing::Values(
        // Error is encoded as sequence of 1-byte code, string.
        // The sequence is terminated by 1-byte code equal to zero.
        // That is the reason why each string contains 'zero' at the end.
        // Each string literal is packed in std::string and std::string will add
        // another 'zero' which will be interpreted as 1-byte terminating code.
        std::make_tuple("blah blah\0"s, DecoderCallbacks::ErrorType::Unknown),
        std::make_tuple("SERRORC1234\0"s, DecoderCallbacks::ErrorType::Error),
        std::make_tuple("SERRORVERRORC1234\0"s, DecoderCallbacks::ErrorType::Error),
        std::make_tuple("SFATALVFATALC22012\0"s, DecoderCallbacks::ErrorType::Fatal),
        std::make_tuple("SPANICVPANICC22012\0"s, DecoderCallbacks::ErrorType::Panic),
        std::make_tuple("SERROR\0VERROR\0C22012\0Mdivision by zero\0Fint.c\0L820\0Rint4div\0"s,
                        DecoderCallbacks::ErrorType::Error),
        // This is the real German message in Postgres > 9.6. It contains keyword
        // in English with V prefix.
        std::make_tuple("SPANIKVPANICC42501Mkonnte Datei »pg_wal/000000010000000100000096« nicht "
                        "öffnen: Permission denAiedFxlog.cL3229RXLogFileInit\0"s,
                        DecoderCallbacks::ErrorType::Panic),
        // This is German message indicating error. The comment field contains word PANIC.
        // Since we do not decode other languages, it should go into Other bucket.
        // This situation can only happen in Postgres < 9.6. Starting with version 9.6
        // messages must have severity in English with prefix V.
        std::make_tuple("SFEHLERCP0001MMy PANIC ugly messageFpl_exec.cL3216Rexec_stmt_raise\0"s,
                        DecoderCallbacks::ErrorType::Unknown)));

// Test parsing N message. It indicate notice
// and carries additional information about the
// purpose of the message.
TEST_P(PostgresProxyNoticeTest, ParseNoticeMsgs) {
  EXPECT_CALL(callbacks_, incNotices(std::get<1>(GetParam())));
  createPostgresMsg(data_, "N", std::get<0>(GetParam()));
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

INSTANTIATE_TEST_SUITE_P(
    PostgresProxyNoticeTestSuite, PostgresProxyNoticeTest,
    ::testing::Values(std::make_tuple("blah blah", DecoderCallbacks::NoticeType::Unknown),
                      std::make_tuple("SblalalaC2345", DecoderCallbacks::NoticeType::Unknown),
                      std::make_tuple("SblahVWARNING23345", DecoderCallbacks::NoticeType::Warning),
                      std::make_tuple("SNOTICEERRORbbal4", DecoderCallbacks::NoticeType::Notice),
                      std::make_tuple("SINFOVblabla", DecoderCallbacks::NoticeType::Info),
                      std::make_tuple("SDEBUGDEBUG", DecoderCallbacks::NoticeType::Debug),
                      std::make_tuple("SLOGGGGINFO", DecoderCallbacks::NoticeType::Log)));

// Test checks if the decoder can detect initial message which indicates
// that protocol uses encryption.
TEST_P(PostgresProxyFrontendEncrDecoderTest, EncyptedTraffic) {
  // Set decoder to wait for initial message.
  decoder_->state(DecoderImpl::State::InitState);

  // Initial state is no-encryption.
  // ASSERT_FALSE(decoder_->encrypted());

  // Indicate that decoder should continue with processing the message.
  ON_CALL(callbacks_, onSSLRequest).WillByDefault(testing::Return(true));

  // Create SSLRequest.
  EXPECT_CALL(callbacks_, incSessionsEncrypted());
  // Add length.
  data_.writeBEInt<uint32_t>(8);
  // 1234 in the most significant 16 bits, and some code in the least significant 16 bits.
  // Add 4 bytes long code
  data_.writeBEInt<uint32_t>(GetParam());
  // Decoder should indicate that it is ready for mode data and entered
  // encrypted state.
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::EncryptedState);
  // ASSERT_TRUE(decoder_->encrypted());
  // Decoder should drain data.
  ASSERT_THAT(data_.length(), 0);

  // Now when decoder detected encrypted traffic is should not
  // react to any messages (even not encrypted ones).
  EXPECT_CALL(callbacks_, incMessagesFrontend()).Times(0);

  createPostgresMsg(data_, "P", "Some message just to fill the payload.");
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::EncryptedState);
  // Decoder should drain data.
  ASSERT_THAT(data_.length(), 0);
}

// Run encryption tests.
// 80877103 is SSL code
// 80877104 is GSS code
INSTANTIATE_TEST_SUITE_P(FrontendEncryptedMessagesTests, PostgresProxyFrontendEncrDecoderTest,
                         ::testing::Values(80877103, 80877104));

// Test onSSLRequest callback.
TEST_F(PostgresProxyDecoderTest, TerminateSSL) {
  // Set decoder to wait for initial message.
  decoder_->state(DecoderImpl::State::InitState);

  // Indicate that decoder should not continue with processing the message
  // because filter will try to terminate SSL session.
  EXPECT_CALL(callbacks_, onSSLRequest()).WillOnce(testing::Return(false));

  // Send initial message requesting SSL.
  data_.writeBEInt<uint32_t>(8);
  // 1234 in the most significant 16 bits, and some code in the least significant 16 bits.
  // Add 4 bytes long code
  data_.writeBEInt<uint32_t>(80877103);
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::Stopped);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InitState);

  // Decoder should interpret the session as clear-text stream.
  ASSERT_FALSE(decoder_->encrypted());
}

TEST_F(PostgresProxyDecoderTest, RejectsPipelinedDataAfterTerminatingSSLRequest) {
  decoder_->state(DecoderImpl::State::InitState);
  ON_CALL(callbacks_, shouldPassthroughSSL()).WillByDefault(testing::Return(false));
  EXPECT_CALL(callbacks_, rejectEncryptionNegotiation("extra data after SSLRequest"));
  EXPECT_CALL(callbacks_, onSSLRequest()).Times(0);

  data_.writeBEInt<uint32_t>(Postgres::Protocol::SSL_REQUEST_MESSAGE_SIZE);
  data_.writeBEInt<uint32_t>(Postgres::Protocol::SSL_REQUEST_CODE);
  data_.add("plaintext startup data");

  EXPECT_EQ(decoder_->onData(data_, true), Decoder::Result::Stopped);
  EXPECT_EQ(decoder_->state(), DecoderImpl::State::RejectedState);
  EXPECT_EQ(data_.length(), 0);
}

// Test verifyDownstreamSSL callback.
TEST_F(PostgresProxyDecoderTest, DownstreamSSL) {
  // Set decoder to wait for initial message.
  decoder_->state(DecoderImpl::State::InitState);

  // if message is not requesting SSL,
  // verifyDownstreamSSL should be called to check
  // if ssl negotiation is done
  // and if require client ssl is set
  EXPECT_CALL(callbacks_, verifyDownstreamSSL);

  // send a init postgres request that is not ssl init request
  createInitialPostgresRequest(data_);

  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

class PostgresProxyUpstreamSSLTest
    : public PostgresProxyDecoderTestBase,
      public ::testing::TestWithParam<std::tuple<std::string, bool, DecoderImpl::State>> {};

TEST_F(PostgresProxyDecoderTest, UpstreamSSLDisabled) {
  // Set decoder to wait for initial message.
  decoder_->state(DecoderImpl::State::InitState);

  createInitialPostgresRequest(data_);

  EXPECT_CALL(callbacks_, shouldEncryptUpstream).WillOnce(testing::Return(false));
  EXPECT_CALL(callbacks_, encryptUpstream(testing::_, testing::_)).Times(0);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

TEST_P(PostgresProxyUpstreamSSLTest, UpstreamSSLEnabled) {
  // Set decoder to wait for initial message.
  decoder_->state(DecoderImpl::State::InitState);

  // Create initial message
  createInitialPostgresRequest(data_);

  EXPECT_CALL(callbacks_, shouldEncryptUpstream).WillOnce(testing::Return(true));
  EXPECT_CALL(callbacks_, sendUpstream);
  ASSERT_THAT(decoder_->onData(data_, true), Decoder::Result::Stopped);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::NegotiatingUpstreamSSL);

  // Simulate various responses from the upstream server.
  // Only "S" and "N" are valid responses.
  data_.add(std::get<0>(GetParam()));

  const bool upstream_accepted = std::get<1>(GetParam());
  EXPECT_CALL(callbacks_, encryptUpstream(upstream_accepted, testing::_))
      .WillOnce(testing::Return(upstream_accepted));
  // The reply from upstream should not be delivered to the client.
  ASSERT_THAT(decoder_->onData(data_, false), Decoder::Result::Stopped);
  ASSERT_THAT(decoder_->state(), std::get<2>(GetParam()));
  ASSERT_TRUE(data_.length() == 0);
}

INSTANTIATE_TEST_SUITE_P(BackendEncryptedMessagesTests, PostgresProxyUpstreamSSLTest,
                         ::testing::Values(
                             // Correct response from the server (encrypt).
                             std::make_tuple("S", true, DecoderImpl::State::InSyncState),
                             // Refusal or invalid response closes the connection.
                             std::make_tuple("N", false, DecoderImpl::State::RejectedState),
                             std::make_tuple("W", false, DecoderImpl::State::RejectedState),
                             std::make_tuple("WRONG", false, DecoderImpl::State::RejectedState)));

class FakeBuffer : public Buffer::Instance {
public:
  MOCK_METHOD(void, addDrainTracker, (std::function<void()>), (override));
  MOCK_METHOD(void, bindAccount, (Buffer::BufferMemoryAccountSharedPtr), (override));
  MOCK_METHOD(void, add, (const void*, uint64_t), (override));
  MOCK_METHOD(void, addBufferFragment, (Buffer::BufferFragment&), (override));
  MOCK_METHOD(void, add, (absl::string_view), (override));
  MOCK_METHOD(void, add, (const Instance&), (override));
  MOCK_METHOD(void, prepend, (absl::string_view), (override));
  MOCK_METHOD(void, prepend, (Instance&), (override));
  MOCK_METHOD(void, copyOut, (size_t, uint64_t, void*), (const, override));
  MOCK_METHOD(uint64_t, copyOutToSlices,
              (uint64_t size, Buffer::RawSlice* slices, uint64_t num_slice), (const, override));
  MOCK_METHOD(void, drain, (uint64_t), (override));
  MOCK_METHOD(Buffer::RawSliceVector, getRawSlices, (std::optional<uint64_t>), (const, override));
  MOCK_METHOD(Buffer::RawSlice, frontSlice, (), (const, override));
  MOCK_METHOD(Buffer::SliceDataPtr, extractMutableFrontSlice, (), (override));
  MOCK_METHOD(Buffer::SliceDataPtr, extractImmutableFrontSlice, (), (override));
  MOCK_METHOD(uint64_t, length, (), (const, override));
  MOCK_METHOD(uint64_t, sliceCount, (), (const, override));
  MOCK_METHOD(void*, linearize, (uint32_t), (override));
  MOCK_METHOD(void, move, (Instance&), (override));
  MOCK_METHOD(void, move, (Instance&, uint64_t), (override));
  MOCK_METHOD(void, move, (Instance&, uint64_t, bool), (override));
  MOCK_METHOD(Buffer::Reservation, reserveForRead, (), (override));
  MOCK_METHOD(Buffer::ReservationSingleSlice, reserveSingleSlice, (uint64_t, bool), (override));
  MOCK_METHOD(void, commit,
              (uint64_t, absl::Span<Buffer::RawSlice>, Buffer::ReservationSlicesOwnerPtr),
              (override));
  MOCK_METHOD(ssize_t, search, (const void*, uint64_t, size_t, size_t), (const, override));
  MOCK_METHOD(bool, startsWith, (absl::string_view), (const, override));
  MOCK_METHOD(std::string, toString, (), (const, override));
  MOCK_METHOD(void, setWatermarks, (uint64_t, uint32_t), (override));
  MOCK_METHOD(uint64_t, highWatermark, (), (const, override));
  MOCK_METHOD(bool, highWatermarkTriggered, (), (const, override));
  MOCK_METHOD(size_t, addFragments, (absl::Span<const absl::string_view>));
};

// Test verifies that decoder calls Buffer::linearize method
// for messages which have associated 'action'.
TEST_F(PostgresProxyDecoderTest, Linearize) {
  decoder_->state(DecoderImpl::State::InSyncState);
  testing::NiceMock<FakeBuffer> fake_buf;
  uint8_t body[] = "test\0";

  // Simulate that decoder reads message which needs processing.
  // Query 'Q' message's body is just string.
  // Message header is 5 bytes and body will contain string "test\0".
  EXPECT_CALL(fake_buf, length).WillRepeatedly(testing::Return(10));
  // The decoder will first ask for 1-byte message type
  // Then for length and finally for message body.
  EXPECT_CALL(fake_buf, copyOut)
      .WillOnce([](size_t start, uint64_t size, void* data) {
        ASSERT_THAT(start, 0);
        ASSERT_THAT(size, 1);
        *(static_cast<char*>(data)) = 'Q';
      })
      .WillOnce([](size_t start, uint64_t size, void* data) {
        ASSERT_THAT(start, 1);
        ASSERT_THAT(size, 4);
        *(static_cast<uint32_t*>(data)) = htonl(9);
      })
      .WillRepeatedly([=](size_t start, uint64_t size, void* data) {
        ASSERT_THAT(start, 0);
        ASSERT_THAT(size, 5);
        memcpy(data, body, 5);
      });

  // It should call "Buffer::linearize".
  EXPECT_CALL(fake_buf, linearize).WillOnce([&](uint32_t) -> void* { return body; });

  ASSERT_THAT(decoder_->onData(fake_buf, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);

  // Simulate that decoder reads message which does not need processing.
  // BindComplete message has type '2' and empty body.
  // Total message length is equal to length of header (5 bytes).
  EXPECT_CALL(fake_buf, length).WillRepeatedly(testing::Return(5));
  // The decoder will first ask for 1-byte message type and next for length.
  EXPECT_CALL(fake_buf, copyOut)
      .WillOnce([](size_t start, uint64_t size, void* data) {
        ASSERT_THAT(start, 0);
        ASSERT_THAT(size, 1);
        *(static_cast<char*>(data)) = '2';
      })
      .WillOnce([](size_t start, uint64_t size, void* data) {
        ASSERT_THAT(start, 1);
        ASSERT_THAT(size, 4);
        *(static_cast<uint32_t*>(data)) = htonl(4);
      });

  // Make sure that decoder does not call linearize.
  EXPECT_CALL(fake_buf, linearize).Times(0);

  ASSERT_THAT(decoder_->onData(fake_buf, false), Decoder::Result::ReadyForNext);
  ASSERT_THAT(decoder_->state(), DecoderImpl::State::InSyncState);
}

} // namespace PostgresProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
