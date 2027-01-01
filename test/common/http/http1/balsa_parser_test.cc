#include <array>
#include <string>
#include <vector>

#include "source/common/http/http1/balsa_parser.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/test_common/test_runtime.h"

#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Http {
namespace Http1 {
namespace {

constexpr char kValidHttpTokenCharacters[] =
    "!#$%&'*+-.0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ^_`abcdefghijklmnopqrstuvwxyz|~";

class RecordingCallbacks : public ParserCallbacks {
public:
  CallbackResult onMessageBegin() override { return CallbackResult::Success; }
  CallbackResult onUrl(const char*, size_t) override { return CallbackResult::Success; }
  CallbackResult onStatus(const char*, size_t) override { return CallbackResult::Success; }
  CallbackResult onHeaderField(const char* data, size_t length) override {
    header_names_.emplace_back(data, length);
    return CallbackResult::Success;
  }
  CallbackResult onHeaderValue(const char*, size_t) override { return CallbackResult::Success; }
  CallbackResult onHeadersComplete() override { return CallbackResult::Success; }
  void bufferBody(const char*, size_t) override {}
  CallbackResult onMessageComplete() override { return CallbackResult::Success; }
  void onChunkHeader(bool) override {}

  const std::vector<std::string>& headerNames() const { return header_names_; }

private:
  std::vector<std::string> header_names_;
};

// Records the method when the headers are complete: the parser frees them with the message.
class MethodRecordingCallbacks : public RecordingCallbacks {
public:
  CallbackResult onHeadersComplete() override {
    method_ = std::string(parser_->methodName());
    return CallbackResult::Success;
  }

  const Parser* parser_ = nullptr;
  std::string method_;
};

TEST(BalsaParserHeaderNameValidationTest, ParsesHeaderNameContainingEveryTokenCharacter) {
  std::string request = "GET / HTTP/1.1\r\n";
  request += kValidHttpTokenCharacters;
  request += ": value\r\n\r\n";

  RecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, false);

  EXPECT_EQ(request.size(), parser.execute(request.data(), request.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  ASSERT_EQ(1, callbacks.headerNames().size());
  EXPECT_EQ(kValidHttpTokenCharacters, callbacks.headerNames()[0]);
}

TEST(BalsaParserHeaderNameValidationTest, RejectsInvalidTokenCharactersInHeaderNames) {
  constexpr std::array<unsigned char, 21> invalid_characters = {
      0x00, ' ', '"', '(',  ')', ',', '/', ';',  '<',  '=', '>',
      '?',  '@', '[', '\\', ']', '{', '}', 0x7f, 0x80, 0xff};

  for (const unsigned char c : invalid_characters) {
    SCOPED_TRACE(testing::Message() << "character code " << static_cast<int>(c));
    std::string request = "GET / HTTP/1.1\r\nbad";
    request.push_back(static_cast<char>(c));
    request += "name: value\r\n\r\n";

    RecordingCallbacks callbacks;
    BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, false);

    parser.execute(request.data(), request.size());

    EXPECT_EQ(ParserStatus::Error, parser.getStatus());
    EXPECT_FALSE(parser.errorMessage().empty());
    EXPECT_TRUE(callbacks.headerNames().empty());
  }
}

TEST(BalsaParserHeaderNameValidationTest, RejectsHighBitHeaderNameCharacterAfterParsing) {
  std::string request = "GET / HTTP/1.1\r\nf";
  request.push_back(static_cast<char>(0xc3));
  request.push_back(static_cast<char>(0xb6));
  request += "o: value\r\n\r\n";

  RecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, false);

  parser.execute(request.data(), request.size());

  EXPECT_EQ(ParserStatus::Error, parser.getStatus());
  EXPECT_EQ("HPE_INVALID_HEADER_TOKEN", parser.errorMessage());
  EXPECT_TRUE(callbacks.headerNames().empty());
}

TEST(BalsaParserMethodValidationTest, ParsesCustomMethodContainingEveryTokenCharacter) {
  std::string request;
  request += kValidHttpTokenCharacters;
  request += " / HTTP/1.1\r\nhost: example.com\r\n\r\n";

  MethodRecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, true);
  callbacks.parser_ = &parser;

  EXPECT_EQ(request.size(), parser.execute(request.data(), request.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ(kValidHttpTokenCharacters, callbacks.method_);
}

// The QUERY method of RFC 10008 is accepted without opting in to custom methods.
TEST(BalsaParserMethodValidationTest, ParsesQueryMethod) {
  const std::string request = "QUERY / HTTP/1.1\r\nhost: example.com\r\n\r\n";

  MethodRecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, false);
  callbacks.parser_ = &parser;

  EXPECT_EQ(request.size(), parser.execute(request.data(), request.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ("QUERY", callbacks.method_);
}

TEST(BalsaParserMethodValidationTest, RejectsQueryMethodWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http1_allow_query_method", "false"}});

  const std::string request = "QUERY / HTTP/1.1\r\nhost: example.com\r\n\r\n";

  RecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, false);

  parser.execute(request.data(), request.size());

  EXPECT_EQ(ParserStatus::Error, parser.getStatus());
  EXPECT_EQ("HPE_INVALID_METHOD", parser.errorMessage());
}

// Disabling the runtime guard must not affect methods other than QUERY.
TEST(BalsaParserMethodValidationTest, ParsesGetMethodWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http1_allow_query_method", "false"}});

  const std::string request = "GET / HTTP/1.1\r\nhost: example.com\r\n\r\n";

  MethodRecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, false);
  callbacks.parser_ = &parser;

  EXPECT_EQ(request.size(), parser.execute(request.data(), request.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ("GET", callbacks.method_);
}

// QUERY is still accepted via `allow_custom_methods` when the runtime guard is disabled, because
// that path does not consult the list of known methods.
TEST(BalsaParserMethodValidationTest, ParsesQueryMethodWithCustomMethodsWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http1_allow_query_method", "false"}});

  const std::string request = "QUERY / HTTP/1.1\r\nhost: example.com\r\n\r\n";

  MethodRecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, request.size(), false, true);
  callbacks.parser_ = &parser;

  EXPECT_EQ(request.size(), parser.execute(request.data(), request.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ("QUERY", callbacks.method_);
}

class FoldCountingCallbacks : public RecordingCallbacks {
public:
  void onObsoleteLineFolding() override { ++folded_messages_; }

  int folded_messages_ = 0;
};

// BalsaFrame reports obsolete line folding as a warning, which leaves the message valid. The parser
// reports the first one in each message to the callbacks, whose default does nothing, and fails
// the message only when configured to reject folding.
TEST(BalsaParserObsoleteLineFoldingTest, ReportsEachFoldedMessageOnce) {
  const std::string folded = "GET / HTTP/1.1\r\nfoo: a\r\n b\r\n c\r\nbar: d\r\n\te\r\n\r\n";
  const std::string unfolded = "GET / HTTP/1.1\r\nfoo: a\r\n\r\n";

  RecordingCallbacks default_callbacks;
  BalsaParser default_parser(MessageType::Request, &default_callbacks, 1024, false, false);
  EXPECT_EQ(folded.size(), default_parser.execute(folded.data(), folded.size()));
  EXPECT_EQ(ParserStatus::Ok, default_parser.getStatus()) << default_parser.errorMessage();

  FoldCountingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, 1024, false, false);
  EXPECT_EQ(folded.size(), parser.execute(folded.data(), folded.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ(1, callbacks.folded_messages_);
  EXPECT_EQ(unfolded.size(), parser.execute(unfolded.data(), unfolded.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ(1, callbacks.folded_messages_);
  EXPECT_EQ(folded.size(), parser.execute(folded.data(), folded.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ(2, callbacks.folded_messages_);

  FoldCountingCallbacks rejecting_callbacks;
  BalsaParser rejecting_parser(MessageType::Request, &rejecting_callbacks, 1024, false, false,
                               /*reject_obsolete_line_folding=*/true);
  rejecting_parser.execute(folded.data(), folded.size());
  EXPECT_EQ(ParserStatus::Error, rejecting_parser.getStatus());
  EXPECT_EQ("obsolete line folding", rejecting_parser.errorMessage());
  EXPECT_EQ(1, rejecting_callbacks.folded_messages_);
}

// The header buffer is freed when a message completes, not when the next one starts, so an idle
// keep-alive connection or an upgraded one, which sends no other message, does not hold it.
TEST(BalsaParserMemoryTest, FreesHeaderBufferWhenMessageCompletes) {
  const std::string request =
      absl::StrCat("GET / HTTP/1.1\r\nx-pad: ", std::string(8192, 'a'), "\r\n\r\n");
  RecordingCallbacks callbacks;
  BalsaParser parser(MessageType::Request, &callbacks, 64 * 1024, false, false);

  Memory::TestUtil::MemoryTest memory_test;
  EXPECT_EQ(request.size(), parser.execute(request.data(), request.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_MEMORY_LE(memory_test.consumedBytes(), 1024);

  // The parser still handles the next message on the connection.
  EXPECT_EQ(request.size(), parser.execute(request.data(), request.size()));
  EXPECT_EQ(ParserStatus::Ok, parser.getStatus()) << parser.errorMessage();
  EXPECT_EQ(2u, callbacks.headerNames().size());
}

} // namespace
} // namespace Http1
} // namespace Http
} // namespace Envoy
