#include "source/extensions/filters/common/mcp/request_validation.h"

#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Mcp {
namespace {

TEST(McpRequestValidationTest, ValidPostContentType) {
  for (const absl::string_view content_type : {
           "application/json",
           "APPLICATION/JSON",
           "Application/Json; charset=utf-8",
           "application/json ; charset=utf-8",
           "application/json\t; charset=utf-8",
           "application/json,text/plain",
       }) {
    Http::TestRequestHeaderMapImpl headers{{"content-type", std::string(content_type)}};
    EXPECT_TRUE(isValidMcpPostContentType(headers)) << content_type;
  }
}

TEST(McpRequestValidationTest, InvalidPostContentType) {
  Http::TestRequestHeaderMapImpl missing_ct{{":method", "POST"}};
  EXPECT_FALSE(isValidMcpPostContentType(missing_ct));

  for (const absl::string_view content_type : {
           "",
           "text/plain",
           "application/xml",
           "application/json-patch+json",
           "application/jsonp",
           "x-application/json",
       }) {
    Http::TestRequestHeaderMapImpl headers{{"content-type", std::string(content_type)}};
    EXPECT_FALSE(isValidMcpPostContentType(headers)) << content_type;
  }
}

TEST(McpRequestValidationTest, ValidPostAccept) {
  for (const absl::string_view accept : {
           "application/json, text/event-stream",
           "text/event-stream, application/json",
           "APPLICATION/JSON, TEXT/EVENT-STREAM",
           "application/json; charset=utf-8, text/event-stream; q=0.9",
           "*/*",
           "*/*; q=0.8",
           "application/*, text/*",
           "application/*, text/event-stream",
           "application/json, text/*",
       }) {
    Http::TestRequestHeaderMapImpl headers{{"accept", std::string(accept)}};
    EXPECT_TRUE(isValidMcpPostAccept(headers)) << accept;
  }

  Http::TestRequestHeaderMapImpl split_headers{
      {"accept", "APPLICATION/JSON; q=1.0"},
      {"accept", "text/event-stream; q=0.5"},
  };
  EXPECT_TRUE(isValidMcpPostAccept(split_headers));
}

TEST(McpRequestValidationTest, InvalidPostAccept) {
  Http::TestRequestHeaderMapImpl missing_accept{{":method", "POST"}};
  EXPECT_FALSE(isValidMcpPostAccept(missing_accept));

  for (const absl::string_view accept : {
           "",
           "application/json",
           "text/event-stream",
           "text/plain",
           // Substring false positives must be rejected.
           "application/jsonp, text/event-stream",
           "application/json, text/event-streaming",
           "application/json-patch+json, text/event-stream",
           "x-application/json, text/event-stream",
           "text/plain; x=*/*",
           "text/plain; param=application/json, text/plain; param=text/event-stream",
           // q=0 exclusions must be rejected.
           "*/*; q=0",
           "application/json; q=0, text/event-stream",
           "application/json, text/event-stream; q=0.0",
           "*/*, application/json; q=0",
           "*/*, text/event-stream; q=0.000",
       }) {
    Http::TestRequestHeaderMapImpl headers{{"accept", std::string(accept)}};
    EXPECT_FALSE(isValidMcpPostAccept(headers)) << accept;
  }
}

TEST(McpRequestValidationTest, ValidAndInvalidPostRequest) {
  Http::TestRequestHeaderMapImpl valid{
      {":method", "POST"},
      {"content-type", "application/json"},
      {"accept", "application/json, text/event-stream"},
  };
  EXPECT_TRUE(isValidMcpPostRequest(valid));

  Http::TestRequestHeaderMapImpl get_method{
      {":method", "GET"},
      {"content-type", "application/json"},
      {"accept", "application/json, text/event-stream"},
  };
  EXPECT_FALSE(isValidMcpPostRequest(get_method));

  Http::TestRequestHeaderMapImpl bad_ct{
      {":method", "POST"},
      {"content-type", "text/plain"},
      {"accept", "application/json, text/event-stream"},
  };
  EXPECT_FALSE(isValidMcpPostRequest(bad_ct));

  Http::TestRequestHeaderMapImpl bad_accept{
      {":method", "POST"},
      {"content-type", "application/json"},
      {"accept", "application/jsonp, text/event-stream"},
  };
  EXPECT_FALSE(isValidMcpPostRequest(bad_accept));
}

} // namespace
} // namespace Mcp
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
