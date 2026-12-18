#include <functional>

#include "envoy/event/dispatcher.h"

#include "source/common/http/headers.h"
#include "source/extensions/filters/http/cache_v2/cache_sessions.h"
#include "source/extensions/filters/http/cache_v2/cache_sessions_impl.h"

#include "test/extensions/filters/http/cache_v2/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace CacheV2 {
namespace {

using ::testing::_;
using ::testing::AllOf;
using ::testing::AnyNumber;
using ::testing::Between;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::ExplainMatchResult;
using ::testing::IsEmpty;
using ::testing::IsNull;
using ::testing::Mock;
using ::testing::MockFunction;
using ::testing::NotNull;
using ::testing::Pointee;
using ::testing::Property;
using ::testing::Return;

template <typename T> T consumeCallback(T& cb) {
  T ret = std::move(cb);
  cb = nullptr;
  return ret;
}

class CacheSessionsTest : public ::testing::Test {
protected:
  Event::SimulatedTimeSystem time_system_;
  Api::ApiPtr api_ = Api::createApiForTest();
  Event::DispatcherPtr dispatcher_ = api_->allocateDispatcher("test_thread");
  std::shared_ptr<CacheSessions> cache_sessions_;
  MockHttpCache* mock_http_cache_;
  Http::MockAsyncClient mock_async_client_;
  std::vector<HttpCache::LookupCallback> captured_lookup_callbacks_;
  std::vector<UpstreamRequest*> fake_upstreams_;
  std::vector<Http::RequestHeaderMapPtr> fake_upstream_sent_headers_;
  std::vector<GetHeadersCallback> fake_upstream_get_headers_callbacks_;
  std::shared_ptr<MockCacheableResponseChecker> mock_cacheable_response_checker_ =
      std::make_shared<MockCacheableResponseChecker>();
  testing::NiceMock<Server::Configuration::MockFactoryContext> mock_factory_context_;

  void advanceTime(std::chrono::milliseconds increment) {
    SystemTime current_time = time_system_.systemTime();
    current_time += increment;
    time_system_.setSystemTime(current_time);
  }

  void SetUp() override {
    EXPECT_CALL(*mock_cacheable_response_checker_, isCacheableResponse)
        .Times(AnyNumber())
        .WillRepeatedly(Return(true));
    auto mock_http_cache = std::make_unique<MockHttpCache>();
    mock_http_cache_ = mock_http_cache.get();
    cache_sessions_ = CacheSessions::create(mock_factory_context_.server_factory_context_,
                                            std::move(mock_http_cache));
    ON_CALL(*mock_http_cache_, lookup)
        .WillByDefault([this](LookupRequest&&, HttpCache::LookupCallback&& cb) {
          captured_lookup_callbacks_.push_back(std::move(cb));
        });
  }

  void pumpDispatcher() { dispatcher_->run(Event::Dispatcher::RunType::Block); }

  void TearDown() override {
    pumpDispatcher();
    // Any residual cache lookups must complete their callbacks to close
    // out ownership of the CacheSessionsEntries.
    for (auto& cb : captured_lookup_callbacks_) {
      if (cb) {
        // Cache entries will be evicted when cache returns an error for lookup.
        EXPECT_CALL(*mock_http_cache_, evict);
        consumeCallback(cb)(absl::UnknownError("test teardown"));
        pumpDispatcher();
      }
    }
    // Any residual upstreams must complete their callbacks to close out
    // ownership of the CacheSessionsEntries.
    for (auto& cb : fake_upstream_get_headers_callbacks_) {
      if (cb) {
        consumeCallback(cb)(nullptr, EndStream::Reset);
        pumpDispatcher();
      }
    }
  }

  UpstreamRequestFactoryPtr mockUpstreamFactory() {
    auto factory = std::make_unique<MockUpstreamRequestFactory>();
    EXPECT_CALL(*factory, create).WillRepeatedly([this]() -> UpstreamRequestPtr {
      auto upstream_request = std::make_unique<MockUpstreamRequest>();
      fake_upstreams_.emplace_back(upstream_request.get());
      fake_upstream_sent_headers_.push_back(nullptr);
      fake_upstream_get_headers_callbacks_.push_back(nullptr);
      // We can't capture the callback inside the FakeUpstream because that
      // causes an ownership cycle.
      int i = fake_upstreams_.size() - 1;
      EXPECT_CALL(*upstream_request, sendHeaders)
          .WillOnce([this, i](Http::RequestHeaderMapPtr headers) {
            fake_upstream_sent_headers_[i] = std::move(headers);
          });
      EXPECT_CALL(*upstream_request, getHeaders)
          .Times(Between(0, 1))
          .WillRepeatedly([this, i](GetHeadersCallback&& cb) {
            fake_upstream_get_headers_callbacks_[i] = std::move(cb);
          });
      return upstream_request;
    });
    return factory;
  }

  Http::TestRequestHeaderMapImpl requestHeaders(absl::string_view path) {
    return Http::TestRequestHeaderMapImpl{
        {"host", "test_host"}, {":path", std::string{path}}, {":scheme", "https"}};
  }

  ActiveLookupRequestPtr testLookupRequest(Http::RequestHeaderMap& headers,
                                           Event::Dispatcher& dispatcher) {
    return std::make_unique<ActiveLookupRequest>(
        headers, mockUpstreamFactory(), "test_cluster", dispatcher, api_->timeSource().systemTime(),
        mock_cacheable_response_checker_, cache_sessions_, false);
  }

  ActiveLookupRequestPtr testLookupRequest(Http::RequestHeaderMap& headers) {
    return testLookupRequest(headers, *dispatcher_);
  }

  ActiveLookupRequestPtr
  testLookupRequestForCacheability(Http::RequestHeaderMap& headers,
                                   bool ignore_request_cache_control_header = false) {
    return std::make_unique<ActiveLookupRequest>(
        headers, std::make_unique<testing::NiceMock<MockUpstreamRequestFactory>>(), "test_cluster",
        *dispatcher_, api_->timeSource().systemTime(), mock_cacheable_response_checker_,
        cache_sessions_, ignore_request_cache_control_header);
  }

  ActiveLookupRequestPtr testLookupRequest(absl::string_view path) {
    auto headers = requestHeaders(path);
    return testLookupRequest(headers);
  }

  ActiveLookupRequestPtr testLookupRequest(absl::string_view path, Event::Dispatcher& dispatcher) {
    auto headers = requestHeaders(path);
    return testLookupRequest(headers, dispatcher);
  }

  ActiveLookupRequestPtr testLookupRangeRequest(absl::string_view path, int start, int end) {
    auto headers = requestHeaders(path);
    headers.addCopy("range", absl::StrCat("bytes=", start, "-", end));
    return testLookupRequest(headers);
  }

  ActiveLookupRequestPtr testLookupRequestWithNoCache(absl::string_view path) {
    auto headers = requestHeaders(path);
    headers.addCopy("cache-control", "no-cache");
    return testLookupRequest(headers);
  }
};

Http::ResponseHeaderMapPtr uncacheableResponseHeaders() {
  auto h = std::make_unique<Http::TestResponseHeaderMapImpl>();
  h->addCopy("cache-control", "no-cache");
  return h;
}

static std::string dateNow() {
  static const DateFormatter formatter{"%a, %d %b %Y %H:%M:%S GMT"};
  SystemTime now = Event::SimulatedTimeSystem().systemTime();
  return formatter.fromTime(now);
}

static std::string dateNowPlus60s() {
  static const DateFormatter formatter{"%a, %d %b %Y %H:%M:%S GMT"};
  SystemTime t = Event::SimulatedTimeSystem().systemTime();
  t += std::chrono::seconds(60);
  return formatter.fromTime(t);
}

Http::ResponseHeaderMapPtr cacheableResponseHeaders(std::optional<uint64_t> content_length = 0) {
  auto h = std::make_unique<Http::TestResponseHeaderMapImpl>();
  h->setStatus("200");
  h->addCopy(":scheme", "http");
  h->addCopy(":method", "GET");
  h->addCopy("cache-control", "max-age=86400");
  h->addCopy("date", dateNow());
  if (content_length.has_value()) {
    h->addCopy("content-length", absl::StrCat(content_length.value()));
  }
  return h;
}

Http::ResponseHeaderMapPtr
cacheableResponseHeadersByExpire(std::optional<uint64_t> content_length = 0) {
  auto h = std::make_unique<Http::TestResponseHeaderMapImpl>();
  h->setStatus("200");
  h->addCopy(":scheme", "http");
  h->addCopy(":method", "GET");
  h->addCopy("expires", dateNowPlus60s());
  h->addCopy("date", dateNow());
  if (content_length.has_value()) {
    h->addCopy("content-length", absl::StrCat(content_length.value()));
  }
  return h;
}

inline constexpr auto KeyHasPath = [](const auto& m) { return Property("path", &Key::path, m); };

inline constexpr auto LookupHasKey = [](const auto& m) {
  return Property("key", &LookupRequest::key, m);
};

inline constexpr auto LookupHasPath = [](const auto& m) { return LookupHasKey(KeyHasPath(m)); };

inline constexpr auto RangeIs = [](const auto& m1, const auto& m2) {
  return AllOf(Property("begin", &AdjustedByteRange::begin, m1),
               Property("end", &AdjustedByteRange::end, m2));
};

MATCHER_P(HasNoHeader, key, "") {
  *result_listener << arg;
  return ExplainMatchResult(IsEmpty(), arg.get(::Envoy::Http::LowerCaseString(std::string(key))),
                            result_listener);
}

MATCHER_P(GetResultHasValue, matcher, "") {
  if (!ExplainMatchResult(Property("size", &Http::HeaderMap::GetResult::size, 1), arg,
                          result_listener)) {
    return false;
  }
  return ExplainMatchResult(matcher, arg[0]->value().getStringView(), result_listener);
}

MATCHER_P2(HasHeader, key, matcher, "") {
  *result_listener << arg;
  return ExplainMatchResult(GetResultHasValue(matcher),
                            arg.get(::Envoy::Http::LowerCaseString(std::string(key))),
                            result_listener);
}

TEST_F(CacheSessionsTest, RequestNoStoreMakesResponseUncacheableUnlessIgnored) {
  Http::TestRequestHeaderMapImpl request_headers = requestHeaders("/no-store");
  request_headers.addCopy(Http::CustomHeaders::get().CacheControl, "no-store");
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};

  ActiveLookupRequestPtr request = testLookupRequestForCacheability(request_headers);
  EXPECT_FALSE(request->isCacheableResponse(response_headers));

  ActiveLookupRequestPtr ignored_request = testLookupRequestForCacheability(request_headers, true);
  EXPECT_TRUE(ignored_request->isCacheableResponse(response_headers));
}

TEST_F(CacheSessionsTest, RequestsForSeparateKeysIssueSeparateLookupRequests) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/b"), _));
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/c"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/b"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/c"), _));
  cache_sessions_->lookup(testLookupRequest("/a"), [](ActiveLookupResultPtr) {});
  cache_sessions_->lookup(testLookupRequest("/b"), [](ActiveLookupResultPtr) {});
  cache_sessions_->lookup(testLookupRequest("/c"), [](ActiveLookupResultPtr) {});
  pumpDispatcher();
  EXPECT_THAT(captured_lookup_callbacks_.size(), Eq(3));
}

TEST_F(CacheSessionsTest, MultipleRequestsForSameKeyIssuesOnlyOneLookupRequest) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(3);
  cache_sessions_->lookup(testLookupRequest("/a"), [](ActiveLookupResultPtr) {});
  cache_sessions_->lookup(testLookupRequest("/a"), [](ActiveLookupResultPtr) {});
  cache_sessions_->lookup(testLookupRequest("/a"), [](ActiveLookupResultPtr) {});
  pumpDispatcher();
  EXPECT_THAT(captured_lookup_callbacks_.size(), Eq(1));
}

TEST_F(CacheSessionsTest, CacheSessionsEntriesExpireOnAdjacentLookup) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/b"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/b"), _));
  cache_sessions_->lookup(testLookupRequest("/a"), [](ActiveLookupResultPtr) {});
  advanceTime(std::chrono::hours(1));
  // request to adjacent resource to trigger expiry of original.
  cache_sessions_->lookup(testLookupRequest("/b"), [](ActiveLookupResultPtr) {});
  // another request for the original resource should have a new lookup because
  // the old entry should have been removed.
  cache_sessions_->lookup(testLookupRequest("/a"), [](ActiveLookupResultPtr) {});
  pumpDispatcher();
  EXPECT_THAT(captured_lookup_callbacks_.size(), Eq(3));
}

TEST_F(CacheSessionsTest, CacheSessionsEntryExpiresOnLookupsOfOtherResources) {
  const std::vector<std::string> paths{"/a", "/b", "/c", "/d", "/e", "/f", "/g", "/h"};
  for (const std::string& path : paths) {
    // Each path is looked up in the cache when its entry is created, and again when the entry is
    // created after it expired.
    EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath(path), _)).Times(2);
    EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath(path), _)).Times(2 * paths.size());
    cache_sessions_->lookup(testLookupRequest(path), [](ActiveLookupResultPtr) {});
  }
  pumpDispatcher();
  auto entries = mock_factory_context_.server_factory_context_.store_.findGaugeByString(
      "cache.cache_sessions_entries.cache_label.mock_cache");
  ASSERT_TRUE(entries.has_value());
  EXPECT_EQ(entries.value().get().value(), paths.size());
  // Each path takes a turn as the only expired entry, so the test does not depend on where the
  // table puts any one entry.
  for (const std::string& stale : paths) {
    SCOPED_TRACE(stale);
    advanceTime(std::chrono::minutes(4));
    for (const std::string& path : paths) {
      if (path != stale) {
        cache_sessions_->lookup(testLookupRequest(path), [](ActiveLookupResultPtr) {});
      }
    }
    // Entries expire 5 minutes after their last request, so only the stale one has expired.
    advanceTime(std::chrono::minutes(2));
    // Each request removes the entry after the one it touches if that entry has expired.
    for (const std::string& path : paths) {
      if (path != stale) {
        cache_sessions_->lookup(testLookupRequest(path), [](ActiveLookupResultPtr) {});
      }
    }
    EXPECT_EQ(entries.value().get().value(), paths.size() - 1);
    pumpDispatcher();
    const size_t lookups = captured_lookup_callbacks_.size();
    // The expired entry was removed, so this request has a new lookup.
    cache_sessions_->lookup(testLookupRequest(stale), [](ActiveLookupResultPtr) {});
    pumpDispatcher();
    EXPECT_EQ(captured_lookup_callbacks_.size(), lookups + 1);
    EXPECT_EQ(entries.value().get().value(), paths.size());
  }
}

TEST_F(CacheSessionsTest, CacheSessionsEntryExpiresOnLookupOfNewResource) {
  constexpr size_t lookups = 9;
  for (size_t i = 0; i < lookups; i++) {
    const std::string path = absl::StrCat("/", i);
    EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath(path), _));
    EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath(path), _));
  }
  auto entries = mock_factory_context_.server_factory_context_.store_.findGaugeByString(
      "cache.cache_sessions_entries.cache_label.mock_cache");
  ASSERT_TRUE(entries.has_value());
  cache_sessions_->lookup(testLookupRequest("/0"), [](ActiveLookupResultPtr) {});
  // Each request creates a new entry after the previous one expired. In a table of two entries
  // the entry after the new one is always the old one, so each request removes it.
  for (size_t i = 1; i < lookups; i++) {
    SCOPED_TRACE(i);
    advanceTime(std::chrono::minutes(6));
    cache_sessions_->lookup(testLookupRequest(absl::StrCat("/", i)), [](ActiveLookupResultPtr) {});
    EXPECT_EQ(entries.value().get().value(), 1U);
  }
  pumpDispatcher();
  EXPECT_THAT(captured_lookup_callbacks_.size(), Eq(lookups));
}

TEST_F(CacheSessionsTest, CacheDeletionDuringLookupStillCompletesLookup) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  ActiveLookupResultPtr result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result](ActiveLookupResultPtr r) { result = std::move(r); });
  // cache gets deleted before lookup callback.
  cache_sessions_.reset();
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(absl::UnknownError("cache fail"));
  pumpDispatcher();
  ASSERT_THAT(result, NotNull());
  EXPECT_THAT(result->status_, Eq(CacheEntryStatus::LookupError));
  // Should have become an upstream pass-through request.
  EXPECT_THAT(result->http_source_.get(), Eq(fake_upstreams_[0]));
}

TEST_F(CacheSessionsTest, CacheMissWithUncacheableResponseProvokesPassThrough) {
  Mock::VerifyAndClearExpectations(mock_cacheable_response_checker_.get());
  EXPECT_CALL(*mock_cacheable_response_checker_, isCacheableResponse)
      .Times(testing::AnyNumber())
      .WillRepeatedly(testing::Return(false));
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(3);
  ActiveLookupResultPtr result1, result2, result3;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  pumpDispatcher();
  // Cache miss.
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  // Upstream request should have been sent.
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  EXPECT_THAT(fake_upstream_sent_headers_[0],
              Pointee(IsSupersetOfHeaders(Http::TestRequestHeaderMapImpl{{":path", "/a"}})));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(1));
  pumpDispatcher();
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(uncacheableResponseHeaders(),
                                                           EndStream::End);
  pumpDispatcher();
  // Uncacheable should have provoked one passthrough upstream request, and
  // given the already existing upstream request to the first result.
  ASSERT_THAT(fake_upstreams_.size(), Eq(2));
  EXPECT_THAT(fake_upstream_sent_headers_[1],
              Pointee(IsSupersetOfHeaders(Http::TestRequestHeaderMapImpl{{":path", "/a"}})));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(2));
  // getHeaders should not have been called yet on the second upstream, because
  // that one is handed to the client unused.
  EXPECT_THAT(fake_upstream_get_headers_callbacks_[1], IsNull());
  Http::ResponseHeaderMapPtr headers1, headers2, headers3;
  EXPECT_THAT(result1->status_, Eq(CacheEntryStatus::Uncacheable));
  EXPECT_THAT(result2->status_, Eq(CacheEntryStatus::Uncacheable));
  // First getHeaders should be retrieving the wrapped already-captured headers from
  // the original upstream.
  result1->http_source_->getHeaders(
      [&headers1](Http::ResponseHeaderMapPtr h, EndStream) { headers1 = std::move(h); });
  // Second one should call the upstream, so now we have a captured callback.
  result2->http_source_->getHeaders(
      [&headers2](Http::ResponseHeaderMapPtr h, EndStream) { headers2 = std::move(h); });
  ASSERT_THAT(fake_upstream_get_headers_callbacks_[1], NotNull());
  consumeCallback(fake_upstream_get_headers_callbacks_[1])(uncacheableResponseHeaders(),
                                                           EndStream::End);
  pumpDispatcher();
  EXPECT_THAT(headers1, Pointee(IsSupersetOfHeaders(
                            Http::TestResponseHeaderMapImpl{{"cache-control", "no-cache"}})));
  EXPECT_THAT(headers2, Pointee(IsSupersetOfHeaders(
                            Http::TestResponseHeaderMapImpl{{"cache-control", "no-cache"}})));
  // Finally, a subsequent request should also be pass-through with no lookup required.
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result3](ActiveLookupResultPtr r) { result3 = std::move(r); });
  pumpDispatcher();
  ASSERT_THAT(result3, NotNull());
  EXPECT_THAT(result3->status_, Eq(CacheEntryStatus::Uncacheable));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(3));
  result3->http_source_->getHeaders(
      [&headers3](Http::ResponseHeaderMapPtr h, EndStream) { headers3 = std::move(h); });
  consumeCallback(fake_upstream_get_headers_callbacks_[2])(uncacheableResponseHeaders(),
                                                           EndStream::End);
  pumpDispatcher();
  EXPECT_THAT(headers3, Pointee(IsSupersetOfHeaders(
                            Http::TestResponseHeaderMapImpl{{"cache-control", "no-cache"}})));
}

TEST_F(CacheSessionsTest, CacheMissWithCacheableResponseProvokesSharedInsertStream) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(3);
  ActiveLookupResultPtr result1, result2, result3;
  auto response_headers = cacheableResponseHeaders();
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  pumpDispatcher();
  // Cache miss.
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  // Upstream request should have been sent.
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  EXPECT_THAT(fake_upstream_sent_headers_[0],
              Pointee(IsSupersetOfHeaders(Http::TestRequestHeaderMapImpl{{":path", "/a"}})));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(1));
  std::shared_ptr<CacheProgressReceiver> progress;
  EXPECT_CALL(
      *mock_http_cache_,
      insert(_, KeyHasPath("/a"), Pointee(IsSupersetOfHeaders(*response_headers)), _, IsNull(), _))
      .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                    HttpSourcePtr,
                    std::shared_ptr<CacheProgressReceiver> receiver) { progress = receiver; });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), EndStream::End);
  pumpDispatcher();
  ASSERT_THAT(progress, NotNull());
  progress->onHeadersInserted(std::make_unique<MockCacheReader>(),
                              Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers),
                              true);
  pumpDispatcher();
  ASSERT_THAT(result1, NotNull());
  // First result should be cache miss because it triggered insertion.
  EXPECT_THAT(result1->status_, Eq(CacheEntryStatus::Miss));
  ASSERT_THAT(result2, NotNull());
  // Second result should be a follower from the insertion.
  EXPECT_THAT(result2->status_, Eq(CacheEntryStatus::Follower));
  // Request after insert is complete should be able to lookup immediately.
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result3](ActiveLookupResultPtr r) { result3 = std::move(r); });
  pumpDispatcher();
  ASSERT_THAT(result3, NotNull());
  EXPECT_THAT(result3->status_, Eq(CacheEntryStatus::Hit));
  // And get headers immediately too.
  Http::ResponseHeaderMapPtr headers3;
  EndStream end_stream;
  result3->http_source_->getHeaders([&](Http::ResponseHeaderMapPtr headers, EndStream es) {
    headers3 = std::move(headers);
    end_stream = es;
  });
  EXPECT_THAT(headers3, Pointee(IsSupersetOfHeaders(*response_headers)));
  EXPECT_THAT(end_stream, Eq(EndStream::End));
}

TEST_F(CacheSessionsTest,
       CacheMissWithCacheableResponseProvokesSharedInsertStreamWithBodyAndTrailers) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(3);
  ActiveLookupResultPtr result1, result2, result3;
  auto response_headers = cacheableResponseHeaders();
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  pumpDispatcher();
  // Cache miss.
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  // Upstream request should have been sent.
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  EXPECT_THAT(fake_upstream_sent_headers_[0],
              Pointee(IsSupersetOfHeaders(Http::TestRequestHeaderMapImpl{{":path", "/a"}})));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(1));
  std::shared_ptr<CacheProgressReceiver> progress;
  MockCacheReader* mock_cache_reader;
  EXPECT_CALL(
      *mock_http_cache_,
      insert(_, KeyHasPath("/a"), Pointee(IsSupersetOfHeaders(*response_headers)), _, NotNull(), _))
      .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                    HttpSourcePtr,
                    std::shared_ptr<CacheProgressReceiver> receiver) { progress = receiver; });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), EndStream::More);
  pumpDispatcher();
  // The upstream was given to the cache; since it's a fake we can forget about
  // that and just have the cache complete its write operations when we choose.
  ASSERT_THAT(progress, NotNull());
  {
    auto m = std::make_unique<MockCacheReader>();
    mock_cache_reader = m.get();
    progress->onHeadersInserted(
        std::move(m), Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), false);
  }
  pumpDispatcher();
  ASSERT_THAT(result1, NotNull());
  // First result should be cache miss because it triggered insertion.
  EXPECT_THAT(result1->status_, Eq(CacheEntryStatus::Miss));
  ASSERT_THAT(result2, NotNull());
  // Second result should be a follower from the existing insertion.
  EXPECT_THAT(result2->status_, Eq(CacheEntryStatus::Follower));
  // Request after header-insert is complete should be able to lookup immediately.
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result3](ActiveLookupResultPtr r) { result3 = std::move(r); });
  pumpDispatcher();
  ASSERT_THAT(result3, NotNull());
  EXPECT_THAT(result3->status_, Eq(CacheEntryStatus::Hit));
  // And get headers immediately too.
  Http::ResponseHeaderMapPtr headers3;
  EndStream end_stream;
  result3->http_source_->getHeaders([&](Http::ResponseHeaderMapPtr headers, EndStream es) {
    headers3 = std::move(headers);
    end_stream = es;
  });
  pumpDispatcher();
  EXPECT_THAT(headers3, Pointee(IsSupersetOfHeaders(*response_headers)));
  EXPECT_THAT(end_stream, Eq(EndStream::More));
  MockFunction<void(Buffer::InstancePtr, EndStream)> body_callback1, body_callback2, body_callback3;
  result1->http_source_->getBody(AdjustedByteRange(0, 5), body_callback1.AsStdFunction());
  result2->http_source_->getBody(AdjustedByteRange(0, 2), body_callback2.AsStdFunction());
  result3->http_source_->getBody(AdjustedByteRange(1, 5), body_callback3.AsStdFunction());
  EXPECT_CALL(*mock_cache_reader, getBody(_, RangeIs(0, 3), _))
      .WillOnce([&](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        cb(std::make_unique<Buffer::OwnedImpl>("abc"), EndStream::More);
      });
  EXPECT_CALL(body_callback1, Call(Pointee(BufferString("abc")), EndStream::More));
  EXPECT_CALL(body_callback2, Call(Pointee(BufferString("ab")), EndStream::More));
  EXPECT_CALL(body_callback3, Call(Pointee(BufferString("bc")), EndStream::More));
  progress->onBodyInserted(AdjustedByteRange(0, 3), false);
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(mock_cache_reader);
  Mock::VerifyAndClearExpectations(&body_callback1);
  Mock::VerifyAndClearExpectations(&body_callback2);
  Mock::VerifyAndClearExpectations(&body_callback3);
  MockFunction<void(Buffer::InstancePtr, EndStream)> body_callback4, body_callback5, body_callback6;
  result1->http_source_->getBody(AdjustedByteRange(3, 5), body_callback4.AsStdFunction());
  result2->http_source_->getBody(AdjustedByteRange(3, 5), body_callback5.AsStdFunction());
  // Issuing a request for body that's in the cache, while other requests are still awaiting
  // body that is not yet in the cache, should skip the queue.
  EXPECT_CALL(*mock_cache_reader, getBody(_, RangeIs(0, 3), _))
      .WillOnce([&](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        cb(std::make_unique<Buffer::OwnedImpl>("abc"), EndStream::More);
      });
  EXPECT_CALL(body_callback6, Call(Pointee(BufferString("abc")), EndStream::More));
  result3->http_source_->getBody(AdjustedByteRange(0, 3), body_callback6.AsStdFunction());
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(&body_callback6);
  Mock::VerifyAndClearExpectations(mock_cache_reader);
  // Finally, insert completing should post to the queued requests.
  EXPECT_CALL(*mock_cache_reader, getBody(_, RangeIs(3, 5), _))
      .WillOnce([&](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        cb(std::make_unique<Buffer::OwnedImpl>("de"), EndStream::More);
      });
  EXPECT_CALL(body_callback4, Call(Pointee(BufferString("de")), EndStream::More));
  EXPECT_CALL(body_callback5, Call(Pointee(BufferString("de")), EndStream::More));
  progress->onBodyInserted(AdjustedByteRange(3, 5), false);
  pumpDispatcher();
  Http::TestResponseTrailerMapImpl trailers{{"x-test", "yes"}};
  MockFunction<void(Http::ResponseTrailerMapPtr, EndStream)> trailers_callback1, trailers_callback2;
  result1->http_source_->getTrailers(trailers_callback1.AsStdFunction());
  pumpDispatcher();
  EXPECT_CALL(trailers_callback1, Call(Pointee(IsSupersetOfHeaders(trailers)), EndStream::End));
  progress->onTrailersInserted(Http::createHeaderMap<Http::ResponseTrailerMapImpl>(trailers));
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(&trailers_callback1);
  EXPECT_CALL(trailers_callback2, Call(Pointee(IsSupersetOfHeaders(trailers)), EndStream::End));
  result2->http_source_->getTrailers(trailers_callback2.AsStdFunction());
  pumpDispatcher();
}

TEST_F(CacheSessionsTest, CacheHitGoesDirectlyToCachedResponses) {
  auto response_headers = cacheableResponseHeaders();
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  ActiveLookupResultPtr result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result](ActiveLookupResultPtr r) { result = std::move(r); });
  pumpDispatcher();
  MockCacheReader* mock_cache_reader;
  // Cache hit.
  Http::TestResponseTrailerMapImpl response_trailers{{"x-test", "yes"}};
  {
    auto m = std::make_unique<MockCacheReader>();
    mock_cache_reader = m.get();
    ResponseMetadata metadata;
    metadata.response_time_ = api_->timeSource().systemTime();
    consumeCallback(captured_lookup_callbacks_[0])(LookupResult{
        std::move(m),
        Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers),
        Http::createHeaderMap<Http::ResponseTrailerMapImpl>(response_trailers),
        std::move(metadata),
        5,
    });
  }
  pumpDispatcher();
  EXPECT_THAT(result->status_, Eq(CacheEntryStatus::Hit));
  MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)> header_callback;
  EXPECT_CALL(header_callback,
              Call(Pointee(IsSupersetOfHeaders(*response_headers)), EndStream::More));
  result->http_source_->getHeaders(header_callback.AsStdFunction());
  MockFunction<void(Buffer::InstancePtr, EndStream)> body_callback1, body_callback2;
  EXPECT_CALL(body_callback1, Call(Pointee(BufferString("abcde")), EndStream::More));
  EXPECT_CALL(*mock_cache_reader, getBody(_, RangeIs(0, 5), _))
      .WillOnce([&](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback cb) {
        cb(std::make_unique<Buffer::OwnedImpl>("abcde"), EndStream::More);
      });
  result->http_source_->getBody(AdjustedByteRange(0, 9999), body_callback1.AsStdFunction());
  pumpDispatcher();
  // Asking for more body when there is no more returns a nullptr indicating it's
  // time for trailers.
  EXPECT_CALL(body_callback2, Call(IsNull(), EndStream::More));
  result->http_source_->getBody(AdjustedByteRange(5, 9999), body_callback2.AsStdFunction());
  pumpDispatcher();
  // Requests beyond the body must also deliver their reset through the dispatcher.
  MockFunction<void(Buffer::InstancePtr, EndStream)> out_of_range_callback;
  EXPECT_CALL(out_of_range_callback, Call).Times(0);
  result->http_source_->getBody(AdjustedByteRange(6, 9999), out_of_range_callback.AsStdFunction());
  Mock::VerifyAndClearExpectations(&out_of_range_callback);
  EXPECT_CALL(out_of_range_callback, Call(IsNull(), EndStream::Reset));
  pumpDispatcher();
  // Then finally the 'filter' asks for trailers, and gets them back immediately.
  MockFunction<void(Http::ResponseTrailerMapPtr, EndStream)> trailer_callback;
  EXPECT_CALL(trailer_callback,
              Call(Pointee(IsSupersetOfHeaders(response_trailers)), EndStream::End));
  result->http_source_->getTrailers(trailer_callback.AsStdFunction());
  pumpDispatcher();
}

class CacheSessionsValidationTest : public CacheSessionsTest,
                                    public testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(UncacheableOrVary, CacheSessionsValidationTest, testing::Bool());

TEST_P(CacheSessionsValidationTest, UncacheableValidationEvictsAndRefetches) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(3);
  EXPECT_CALL(*mock_http_cache_, updateHeaders).Times(0);
  EXPECT_CALL(*mock_http_cache_, insert).Times(0);
  ActiveLookupResultPtr result1, result2, result3;
  auto request_headers = requestHeaders("/a");
  request_headers.addCopy("cookie", "user=alice");
  cache_sessions_->lookup(testLookupRequest(request_headers),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  pumpDispatcher();

  auto cached_headers = cacheableResponseHeaders(5);
  cached_headers->setCopy(Http::CustomHeaders::get().CacheControl, "public, max-age=0");
  cached_headers->setCopy(Http::CustomHeaders::get().Etag, "\"v1\"");
  ResponseMetadata metadata;
  metadata.response_time_ = api_->timeSource().systemTime() - std::chrono::seconds(1);
  consumeCallback(captured_lookup_callbacks_[0])(
      LookupResult{std::make_unique<testing::StrictMock<MockCacheReader>>(),
                   std::move(cached_headers), nullptr, metadata, 5});
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_sent_headers_.size(), 1);
  EXPECT_THAT(fake_upstream_sent_headers_[0], Pointee(HasHeader("if-none-match", "\"v1\"")));

  // A second user's request waits on the same validation.
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  const std::string validation_cache_control =
      GetParam() ? "public, max-age=60" : "private, max-age=60";
  EXPECT_CALL(*mock_cacheable_response_checker_,
              isCacheableResponse(AllOf(
                  HasHeader(":status", "200"), HasHeader("cache-control", validation_cache_control),
                  HasHeader("content-length", "5"), HasHeader("set-cookie", "sid=alice-secret"))))
      .WillOnce(Return(GetParam()));
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  auto validation_headers = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{":status", "304"},
                                      {"etag", "\"v1\""},
                                      {"cache-control", validation_cache_control},
                                      {"set-cookie", "sid=alice-secret"}});
  if (GetParam()) {
    // Vary must also be rejected, even if the configured checker allows it.
    validation_headers->addCopy("vary", "cookie");
  }
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(std::move(validation_headers),
                                                           EndStream::End);
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_sent_headers_.size(), 2);
  EXPECT_THAT(fake_upstream_sent_headers_[1],
              Pointee(AllOf(HasNoHeader("if-none-match"), HasHeader("cookie", "user=alice"))));
  EXPECT_THAT(result1, IsNull());
  EXPECT_THAT(result2, IsNull());

  // An uncacheable full response goes only to Alice; Bob gets his own upstream.
  EXPECT_CALL(*mock_cacheable_response_checker_, isCacheableResponse).WillOnce(Return(false));
  auto private_headers = cacheableResponseHeaders(5);
  private_headers->setCopy(Http::CustomHeaders::get().CacheControl, "private, max-age=60");
  private_headers->addCopy(Http::Headers::get().SetCookie, "sid=alice-secret");
  consumeCallback(fake_upstream_get_headers_callbacks_[1])(std::move(private_headers),
                                                           EndStream::More);
  pumpDispatcher();
  ASSERT_THAT(result1, NotNull());
  ASSERT_THAT(result2, NotNull());
  EXPECT_EQ(result1->status_, CacheEntryStatus::Uncacheable);
  EXPECT_EQ(result2->status_, CacheEntryStatus::Uncacheable);
  ASSERT_EQ(fake_upstreams_.size(), 3);
  EXPECT_EQ(result2->http_source_.get(), fake_upstreams_[2]);
  EXPECT_THAT(fake_upstream_sent_headers_[2],
              Pointee(AllOf(HasNoHeader("cookie"), HasNoHeader("if-none-match"))));

  // Subsequent requests must also go upstream instead of using the evicted entry.
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result3](ActiveLookupResultPtr r) { result3 = std::move(r); });
  pumpDispatcher();
  ASSERT_THAT(result3, NotNull());
  EXPECT_EQ(result3->status_, CacheEntryStatus::Uncacheable);
  ASSERT_EQ(fake_upstreams_.size(), 4);
}

class CacheableValidationTest : public CacheSessionsTest,
                                public testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(RequestNoStore, CacheableValidationTest, testing::Bool());

TEST_P(CacheableValidationTest, ChecksMergedHeadersAndKeepsCachedEntry) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, evict).Times(0);
  EXPECT_CALL(*mock_http_cache_, insert).Times(0);
  auto request_headers = requestHeaders("/a");
  request_headers.addCopy("cache-control", GetParam() ? "no-cache, no-store" : "no-cache");
  ActiveLookupResultPtr result;
  cache_sessions_->lookup(testLookupRequest(request_headers),
                          [&result](ActiveLookupResultPtr r) { result = std::move(r); });
  pumpDispatcher();
  auto cached_headers = cacheableResponseHeaders(5);
  cached_headers->setCopy(Http::CustomHeaders::get().CacheControl, "public, max-age=60");
  cached_headers->setCopy(Http::CustomHeaders::get().Etag, "\"v1\"");
  ResponseMetadata metadata;
  metadata.response_time_ = api_->timeSource().systemTime() - std::chrono::seconds(1);
  consumeCallback(captured_lookup_callbacks_[0])(
      LookupResult{std::make_unique<testing::StrictMock<MockCacheReader>>(),
                   std::move(cached_headers), nullptr, metadata, 5});
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 1);
  // A 304 can omit Cache-Control. Check cacheability after inheriting it and the status.
  EXPECT_CALL(*mock_cacheable_response_checker_,
              isCacheableResponse(AllOf(HasHeader(":status", "200"),
                                        HasHeader("cache-control", "public, max-age=60"),
                                        HasHeader("content-length", "5"))))
      .WillOnce(Return(true));
  EXPECT_CALL(*mock_http_cache_, updateHeaders(_, KeyHasPath("/a"), _, _));
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      std::make_unique<Http::TestResponseHeaderMapImpl>(
          Http::TestResponseHeaderMapImpl{{":status", "304"}, {"etag", "\"v1\""}}),
      EndStream::End);
  pumpDispatcher();
  ASSERT_THAT(result, NotNull());
  EXPECT_EQ(result->status_, CacheEntryStatus::Validated);

  // The request's no-store directive must not remove the shared entry for later requests.
  ActiveLookupResultPtr next_result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&next_result](ActiveLookupResultPtr r) { next_result = std::move(r); });
  pumpDispatcher();
  ASSERT_THAT(next_result, NotNull());
  EXPECT_EQ(next_result->status_, CacheEntryStatus::Hit);
  EXPECT_EQ(fake_upstream_sent_headers_.size(), 1);
}

TEST_F(CacheSessionsTest, CacheInsertFailureResetsLookupsAndWillLookupAgain) {
  auto second_dispatcher = api_->allocateDispatcher("second_subscriber");
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(3);
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a"))).Times(2);
  ActiveLookupResultPtr result1, result2, result3;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  cache_sessions_->lookup(testLookupRequest("/a", *second_dispatcher),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  std::shared_ptr<CacheProgressReceiver> progress;
  EXPECT_CALL(*mock_http_cache_, insert)
      .WillRepeatedly(
          [&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata, HttpSourcePtr,
              std::shared_ptr<CacheProgressReceiver> receiver) { progress = std::move(receiver); });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(cacheableResponseHeadersByExpire(),
                                                           EndStream::End);
  pumpDispatcher();
  progress->onInsertFailed(absl::UnavailableError("upstream reset"));
  EXPECT_EQ(result1, nullptr);
  EXPECT_EQ(result2, nullptr);
  pumpDispatcher();
  EXPECT_EQ(result2, nullptr);
  second_dispatcher->run(Event::Dispatcher::RunType::Block);
  ASSERT_NE(result1, nullptr);
  ASSERT_NE(result2, nullptr);
  EXPECT_EQ(result1->status_, CacheEntryStatus::UpstreamReset);
  EXPECT_EQ(result2->status_, CacheEntryStatus::UpstreamReset);
  EXPECT_EQ(result1->http_source_, nullptr);
  EXPECT_EQ(result2->http_source_, nullptr);
  EXPECT_EQ(fake_upstreams_.size(), 1);

  // The next request starts a new cache lookup and a new population request.
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result3](ActiveLookupResultPtr r) { result3 = std::move(r); });
  pumpDispatcher();
  ASSERT_EQ(captured_lookup_callbacks_.size(), 2);
  consumeCallback(captured_lookup_callbacks_[1])(LookupResult{});
  pumpDispatcher();
  ASSERT_EQ(fake_upstreams_.size(), 2);
  consumeCallback(fake_upstream_get_headers_callbacks_[1])(cacheableResponseHeaders(),
                                                           EndStream::End);
  pumpDispatcher();
  progress->onInsertFailed(absl::UnavailableError("another upstream reset"));
  pumpDispatcher();
  ASSERT_NE(result3, nullptr);
  EXPECT_EQ(result3->status_, CacheEntryStatus::UpstreamReset);
  EXPECT_EQ(result3->http_source_, nullptr);
  EXPECT_EQ(fake_upstreams_.size(), 2);
}

TEST_F(CacheSessionsTest, LateInsertFailureDoesNotAbortReplacementUpstream) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  ActiveLookupResultPtr original_result, replacement_result;
  cache_sessions_->lookup(testLookupRangeRequest("/a", 0, 4),
                          [&](ActiveLookupResultPtr r) { original_result = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  std::shared_ptr<CacheProgressReceiver> original_progress, replacement_progress;
  EXPECT_CALL(*mock_http_cache_, insert)
      .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                    HttpSourcePtr, std::shared_ptr<CacheProgressReceiver> receiver) {
        original_progress = std::move(receiver);
      })
      .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                    HttpSourcePtr, std::shared_ptr<CacheProgressReceiver> receiver) {
        replacement_progress = std::move(receiver);
      });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(cacheableResponseHeaders(10),
                                                           EndStream::More);
  pumpDispatcher();
  auto reader = std::make_unique<testing::StrictMock<MockCacheReader>>();
  EXPECT_CALL(*reader, getBody)
      .WillOnce([](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        cb(nullptr, EndStream::Reset);
      });
  original_progress->onHeadersInserted(std::move(reader), cacheableResponseHeaders(10), false);
  original_progress->onBodyInserted(AdjustedByteRange(0, 5), false);
  pumpDispatcher();
  ASSERT_NE(original_result, nullptr);
  testing::StrictMock<MockFunction<void(Buffer::InstancePtr, EndStream)>> body_cb;
  EXPECT_CALL(body_cb, Call(IsNull(), EndStream::Reset));
  original_result->http_source_->getBody(AdjustedByteRange(0, 5), body_cb.AsStdFunction());
  pumpDispatcher();

  // A cache read error has aborted this session, but its insertion is still in flight.
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&](ActiveLookupResultPtr r) { replacement_result = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[1])(LookupResult{});
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 2);

  // The original slow upstream resets while the replacement is waiting for headers.
  // Previously this cleared the replacement's subscribers, then receiving its headers crashed.
  original_progress->onInsertFailed(absl::UnavailableError("upstream reset"));
  pumpDispatcher();
  EXPECT_EQ(replacement_result, nullptr);
  EXPECT_EQ(fake_upstreams_.size(), 2);
  consumeCallback(fake_upstream_get_headers_callbacks_[1])(cacheableResponseHeaders(10),
                                                           EndStream::More);
  pumpDispatcher();
  ASSERT_NE(replacement_progress, nullptr);
  replacement_progress->onHeadersInserted(std::make_unique<testing::StrictMock<MockCacheReader>>(),
                                          cacheableResponseHeaders(10), false);
  pumpDispatcher();
  ASSERT_NE(replacement_result, nullptr);
  EXPECT_EQ(replacement_result->status_, CacheEntryStatus::Miss);

  original_progress->onHeadersInserted(std::make_unique<testing::StrictMock<MockCacheReader>>(),
                                       cacheableResponseHeaders(10), false);
  original_progress->onBodyInserted(AdjustedByteRange(5, 10), true);
  original_progress->onTrailersInserted(std::make_unique<Http::TestResponseTrailerMapImpl>());

  // Clients retaining the failed session must reset instead of reading the replacement.
  testing::StrictMock<MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)>> headers_cb;
  EXPECT_CALL(headers_cb, Call(IsNull(), EndStream::Reset));
  original_result->http_source_->getHeaders(headers_cb.AsStdFunction());
  EXPECT_CALL(body_cb, Call(IsNull(), EndStream::Reset));
  original_result->http_source_->getBody(AdjustedByteRange(0, 5), body_cb.AsStdFunction());
  testing::StrictMock<MockFunction<void(Http::ResponseTrailerMapPtr, EndStream)>> trailers_cb;
  EXPECT_CALL(trailers_cb, Call(IsNull(), EndStream::Reset));
  original_result->http_source_->getTrailers(trailers_cb.AsStdFunction());
  pumpDispatcher();
}

TEST_F(CacheSessionsTest, LateCacheReadDoesNotReviveFailedSession) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  ActiveLookupResultPtr result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&](ActiveLookupResultPtr r) { result = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  std::shared_ptr<CacheProgressReceiver> progress;
  EXPECT_CALL(*mock_http_cache_, insert)
      .WillOnce(
          [&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata, HttpSourcePtr,
              std::shared_ptr<CacheProgressReceiver> receiver) { progress = std::move(receiver); });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(cacheableResponseHeaders(10),
                                                           EndStream::More);
  pumpDispatcher();
  auto reader = std::make_unique<testing::StrictMock<MockCacheReader>>();
  GetBodyCallback read_callback;
  EXPECT_CALL(*reader, getBody)
      .WillOnce([&](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        read_callback = std::move(cb);
      });
  progress->onHeadersInserted(std::move(reader), cacheableResponseHeaders(10), false);
  progress->onBodyInserted(AdjustedByteRange(0, 5), false);
  pumpDispatcher();
  testing::StrictMock<MockFunction<void(Buffer::InstancePtr, EndStream)>> body_cb;
  EXPECT_CALL(body_cb, Call(IsNull(), EndStream::Reset));
  result->http_source_->getBody(AdjustedByteRange(0, 5), body_cb.AsStdFunction());
  pumpDispatcher();
  ASSERT_TRUE(read_callback);
  progress->onInsertFailed(absl::UnavailableError("upstream reset"));
  pumpDispatcher();
  // The subscriber has already been reset. A successful late read must be discarded.
  consumeCallback(read_callback)(std::make_unique<Buffer::OwnedImpl>("abcde"), EndStream::More);
  testing::StrictMock<MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)>> headers_cb;
  EXPECT_CALL(headers_cb, Call(IsNull(), EndStream::Reset));
  result->http_source_->getHeaders(headers_cb.AsStdFunction());
  pumpDispatcher();
}

TEST_F(CacheSessionsTest, FailedSessionResetsLateLookupsAndDiscardsUpstreamHeaders) {
  auto request = testLookupRequest("/a");
  auto session = std::make_shared<CacheSession>(
      std::static_pointer_cast<CacheSessionsImpl>(cache_sessions_), request->key());
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  EXPECT_CALL(*mock_http_cache_, insert).Times(0);
  ActiveLookupResultPtr result;
  session->getLookupResult(std::move(request),
                           [&](ActiveLookupResultPtr r) { result = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  session->onInsertFailed(absl::UnavailableError("upstream reset"));
  pumpDispatcher();
  ASSERT_NE(result, nullptr);
  EXPECT_EQ(result->status_, CacheEntryStatus::UpstreamReset);
  EXPECT_EQ(result->http_source_, nullptr);
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(cacheableResponseHeaders(),
                                                           EndStream::End);

  // A lookup that already acquired this session before the abort must also reset.
  result.reset();
  session->getLookupResult(testLookupRequest("/a"),
                           [&](ActiveLookupResultPtr r) { result = std::move(r); });
  EXPECT_EQ(result, nullptr);
  pumpDispatcher();
  ASSERT_NE(result, nullptr);
  EXPECT_EQ(result->status_, CacheEntryStatus::UpstreamReset);
  EXPECT_EQ(result->http_source_, nullptr);
}

TEST_F(CacheSessionsTest, CacheInsertFailureResetsStreamingContexts) {
  auto second_dispatcher = api_->allocateDispatcher("second_subscriber");
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);
  ActiveLookupResultPtr result1, result2;
  auto response_headers = cacheableResponseHeaders();
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  cache_sessions_->lookup(testLookupRequest("/a", *second_dispatcher),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  pumpDispatcher();
  // Cache miss.
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  // Upstream request should have been sent.
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  EXPECT_THAT(fake_upstream_sent_headers_[0],
              Pointee(IsSupersetOfHeaders(Http::TestRequestHeaderMapImpl{{":path", "/a"}})));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(1));
  std::shared_ptr<CacheProgressReceiver> progress;
  EXPECT_CALL(
      *mock_http_cache_,
      insert(_, KeyHasPath("/a"), Pointee(IsSupersetOfHeaders(*response_headers)), _, IsNull(), _))
      .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                    HttpSourcePtr,
                    std::shared_ptr<CacheProgressReceiver> receiver) { progress = receiver; });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), EndStream::End);
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(mock_http_cache_);
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  progress->onHeadersInserted(std::make_unique<MockCacheReader>(),
                              Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers),
                              false);
  pumpDispatcher();
  second_dispatcher->run(Event::Dispatcher::RunType::Block);
  ASSERT_THAT(result1->http_source_, NotNull());
  ASSERT_THAT(result2->http_source_, NotNull());
  MockFunction<void(Buffer::InstancePtr, EndStream)> body_callback;
  MockFunction<void(Http::ResponseTrailerMapPtr, EndStream)> trailers_callback;
  result1->http_source_->getBody(AdjustedByteRange(0, 5), body_callback.AsStdFunction());
  result2->http_source_->getTrailers(trailers_callback.AsStdFunction());
  EXPECT_CALL(body_callback, Call).Times(0);
  EXPECT_CALL(trailers_callback, Call).Times(0);
  progress->onInsertFailed(absl::InternalError("test error"));
  Mock::VerifyAndClearExpectations(&body_callback);
  EXPECT_CALL(body_callback, Call(IsNull(), EndStream::Reset));
  pumpDispatcher();
  // Pumping the first subscriber's dispatcher must not notify the second subscriber.
  Mock::VerifyAndClearExpectations(&trailers_callback);
  EXPECT_CALL(trailers_callback, Call(IsNull(), EndStream::Reset));
  second_dispatcher->run(Event::Dispatcher::RunType::Block);
}

TEST_F(CacheSessionsTest, MismatchedSizeAndContentLengthFromUpstreamLogsAnError) {
  EXPECT_LOG_CONTAINS(
      "error", "cache insert for test_host/a had content-length header 5 but actual size 3", {
        EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
        EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
        ActiveLookupResultPtr result1;
        auto response_headers = cacheableResponseHeaders(5);
        cache_sessions_->lookup(testLookupRequest("/a"),
                                [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
        pumpDispatcher();
        // Cache miss.
        consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
        pumpDispatcher();
        // Upstream request should have been sent.
        ASSERT_THAT(fake_upstreams_.size(), Eq(1));
        std::shared_ptr<CacheProgressReceiver> progress;
        // Cacheable response.
        EXPECT_CALL(*mock_http_cache_,
                    insert(_, KeyHasPath("/a"), Pointee(IsSupersetOfHeaders(*response_headers)), _,
                           NotNull(), _))
            .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                          HttpSourcePtr, std::shared_ptr<CacheProgressReceiver> receiver) {
              progress = receiver;
            });
        consumeCallback(fake_upstream_get_headers_callbacks_[0])(
            Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), EndStream::More);
        pumpDispatcher();
        // The upstream was given to the cache; since it's a fake we can forget about
        // that and just have the cache complete its write operations when we choose.
        ASSERT_THAT(progress, NotNull());
        progress->onHeadersInserted(
            std::make_unique<MockCacheReader>(),
            Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), false);
        pumpDispatcher();
        // Actual body only 3 bytes despite content-length 5.
        progress->onBodyInserted(AdjustedByteRange(0, 3), true);
        pumpDispatcher();
      });
}

TEST_F(CacheSessionsTest, RangeRequestMissGetsFullResourceFromUpstreamAndServesRanges) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);
  ActiveLookupResultPtr result1, result2;
  auto response_headers = cacheableResponseHeaders(1024);
  cache_sessions_->lookup(testLookupRangeRequest("/a", 0, 5),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  cache_sessions_->lookup(testLookupRangeRequest("/a", 5, 10),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  pumpDispatcher();
  // Cache miss.
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  // Upstream request should have been sent.
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  // Upstream request should have had the range header removed.
  EXPECT_THAT(fake_upstream_sent_headers_[0],
              Pointee(AllOf(IsSupersetOfHeaders(Http::TestRequestHeaderMapImpl{{":path", "/a"}}),
                            HasNoHeader("range"))));
  std::shared_ptr<CacheProgressReceiver> progress;
  // Cacheable response.
  EXPECT_CALL(
      *mock_http_cache_,
      insert(_, KeyHasPath("/a"), Pointee(IsSupersetOfHeaders(*response_headers)), _, IsNull(), _))
      .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                    HttpSourcePtr,
                    std::shared_ptr<CacheProgressReceiver> receiver) { progress = receiver; });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), EndStream::End);
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(mock_http_cache_);
  MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)> headers_callback1, headers_callback2;
  progress->onHeadersInserted(std::unique_ptr<MockCacheReader>(),
                              Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers),
                              false);
  pumpDispatcher();
  EXPECT_CALL(headers_callback1,
              Call(Pointee(AllOf(HasHeader(":status", "206"), HasHeader("content-length", "6"),
                                 HasHeader("content-range", "bytes 0-5/1024"))),
                   EndStream::More));
  EXPECT_CALL(headers_callback2,
              Call(Pointee(AllOf(HasHeader(":status", "206"), HasHeader("content-length", "6"),
                                 HasHeader("content-range", "bytes 5-10/1024"))),
                   EndStream::More));
  ASSERT_THAT(result1, NotNull());
  result1->http_source_->getHeaders(headers_callback1.AsStdFunction());
  result2->http_source_->getHeaders(headers_callback2.AsStdFunction());
  Mock::VerifyAndClearExpectations(&headers_callback1);
  Mock::VerifyAndClearExpectations(&headers_callback2);
  // No need to test the body behavior here because it's no different than
  // how body ranges are requested by any other request - the difference
  // in behavior there is controlled by the filter which is outside the scope
  // of CacheSessions unit tests.
}

TEST_F(CacheSessionsTest, RangeRequestWhenLengthIsUnknownReturnsNotSatisfiable) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  ActiveLookupResultPtr result1;
  auto response_headers = cacheableResponseHeaders(0);
  cache_sessions_->lookup(testLookupRangeRequest("/a", 0, 5),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  pumpDispatcher();
  // Cache miss.
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  // Upstream request should have been sent.
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  // Upstream request should have had the range header removed.
  EXPECT_THAT(fake_upstream_sent_headers_[0],
              Pointee(AllOf(IsSupersetOfHeaders(Http::TestRequestHeaderMapImpl{{":path", "/a"}}),
                            HasNoHeader("range"))));
  std::shared_ptr<CacheProgressReceiver> progress;
  // Cacheable response.
  EXPECT_CALL(
      *mock_http_cache_,
      insert(_, KeyHasPath("/a"), Pointee(IsSupersetOfHeaders(*response_headers)), _, IsNull(), _))
      .WillOnce([&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata,
                    HttpSourcePtr,
                    std::shared_ptr<CacheProgressReceiver> receiver) { progress = receiver; });
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers), EndStream::End);
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(mock_http_cache_);
  MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)> headers_callback1;
  progress->onHeadersInserted(std::unique_ptr<MockCacheReader>(),
                              Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers),
                              false);
  pumpDispatcher();
  EXPECT_CALL(headers_callback1, Call(Pointee(HasHeader(":status", "416")), EndStream::End));
  ASSERT_THAT(result1, NotNull());
  result1->http_source_->getHeaders(headers_callback1.AsStdFunction());
  Mock::VerifyAndClearExpectations(&headers_callback1);
}

// The Range header field is evaluated after evaluating the precondition header
// fields defined in Section 13.1, and only if the result in absence of the Range
// header field would be a 200 (OK) response.
// https://httpwg.org/specs/rfc9110.html#field.range
TEST_F(CacheSessionsTest, RangeRequestOnCached404DoesNotRewriteTo206) {
  auto response_headers = cacheableResponseHeaders(100);
  response_headers->setStatus("404");
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  ActiveLookupResultPtr result;
  cache_sessions_->lookup(testLookupRangeRequest("/a", 0, 5),
                          [&result](ActiveLookupResultPtr r) { result = std::move(r); });
  pumpDispatcher();
  ResponseMetadata metadata;
  metadata.response_time_ = api_->timeSource().systemTime();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{
      std::make_unique<MockCacheReader>(),
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*response_headers),
      nullptr,
      std::move(metadata),
      100,
  });
  pumpDispatcher();
  ASSERT_THAT(result, NotNull());
  EXPECT_THAT(result->status_, Eq(CacheEntryStatus::Hit));
  MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)> headers_callback;
  EXPECT_CALL(headers_callback,
              Call(Pointee(AllOf(HasHeader(":status", "404"), HasHeader("content-length", "100"),
                                 HasNoHeader("content-range"))),
                   EndStream::More));
  result->http_source_->getHeaders(headers_callback.AsStdFunction());
  Mock::VerifyAndClearExpectations(&headers_callback);
}

TEST_F(CacheSessionsTest, PassthroughWithUpstreamResetCallsGetHeadersCallbackWithNullPointer) {
  Mock::VerifyAndClearExpectations(mock_cacheable_response_checker_.get());
  EXPECT_CALL(*mock_cacheable_response_checker_, isCacheableResponse)
      .Times(testing::AnyNumber())
      .WillOnce(testing::Return(false));
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);

  ActiveLookupResultPtr result1;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result1](ActiveLookupResultPtr r) { result1 = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  // Upstream request should have been sent.
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(1));
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(uncacheableResponseHeaders(),
                                                           EndStream::End);
  pumpDispatcher();
  ASSERT_THAT(result1, NotNull());
  EXPECT_THAT(result1->status_, Eq(CacheEntryStatus::Uncacheable));

  ActiveLookupResultPtr result2;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result2](ActiveLookupResultPtr r) { result2 = std::move(r); });
  pumpDispatcher();
  ASSERT_THAT(result2, NotNull());
  EXPECT_THAT(result2->status_, Eq(CacheEntryStatus::Uncacheable));
  ASSERT_THAT(fake_upstreams_.size(), Eq(2));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(2));
  EXPECT_THAT(fake_upstream_get_headers_callbacks_[1], IsNull());
  Http::ResponseHeaderMapPtr headers2;
  result2->http_source_->getHeaders(
      [&headers2](Http::ResponseHeaderMapPtr h, EndStream) { headers2 = std::move(h); });
  ASSERT_THAT(fake_upstream_get_headers_callbacks_[1], NotNull());
  // Simulate an upstream reset by calling the get headers callback with a nullptr and reset end
  // stream.
  consumeCallback(fake_upstream_get_headers_callbacks_[1])(nullptr, EndStream::Reset);
  EXPECT_THAT(headers2, IsNull());
}

TEST_F(CacheSessionsTest, UpstreamResetDuringCacheMissReportsUpstreamReset) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  ActiveLookupResultPtr result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result](ActiveLookupResultPtr r) { result = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(1));
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(nullptr, EndStream::Reset);
  pumpDispatcher();
  ASSERT_THAT(result, NotNull());
  EXPECT_THAT(result->status_, Eq(CacheEntryStatus::UpstreamReset));
}

TEST_F(CacheSessionsTest, ValidationResetPreservesHitWithCacheReadInFlight) {
  auto reader_dispatcher = api_->allocateDispatcher("cache_reader");
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(4);
  EXPECT_CALL(*mock_http_cache_, evict).Times(0);
  ActiveLookupResultPtr hit_result, validation_result;
  cache_sessions_->lookup(testLookupRequest("/a", *reader_dispatcher),
                          [&](ActiveLookupResultPtr r) { hit_result = std::move(r); });
  reader_dispatcher->run(Event::Dispatcher::RunType::Block);
  auto reader = std::make_unique<testing::StrictMock<MockCacheReader>>();
  GetBodyCallback read_callback;
  EXPECT_CALL(*reader, getBody(_, RangeIs(0, 5), _))
      .WillOnce([&](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        read_callback = std::move(cb);
      });
  Http::TestResponseTrailerMapImpl trailers{{"x-test", "yes"}};
  consumeCallback(captured_lookup_callbacks_[0])(
      LookupResult{std::move(reader), cacheableResponseHeaders(5),
                   Http::createHeaderMap<Http::ResponseTrailerMapImpl>(trailers),
                   ResponseMetadata{api_->timeSource().systemTime()}, 5});
  reader_dispatcher->run(Event::Dispatcher::RunType::Block);
  ASSERT_NE(hit_result, nullptr);
  EXPECT_EQ(hit_result->status_, CacheEntryStatus::Hit);
  testing::StrictMock<MockFunction<void(Buffer::InstancePtr, EndStream)>> body_cb;
  uint64_t body_deliveries = 0;
  EXPECT_CALL(body_cb, Call(Pointee(BufferString("abcde")), EndStream::More))
      .WillOnce([&](Buffer::InstancePtr, EndStream) { ++body_deliveries; });
  hit_result->http_source_->getBody(AdjustedByteRange(0, 5), body_cb.AsStdFunction());
  reader_dispatcher->run(Event::Dispatcher::RunType::Block);
  ASSERT_TRUE(read_callback);

  // A no-cache request starts validation while the earlier hit is still reading its body.
  cache_sessions_->lookup(testLookupRequestWithNoCache("/a"),
                          [&](ActiveLookupResultPtr r) { validation_result = std::move(r); });
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 1);
  auto subscribers = mock_factory_context_.server_factory_context_.store_.findGaugeByString(
      "cache.cache_sessions_subscribers.cache_label.mock_cache");
  ASSERT_TRUE(subscribers.has_value());
  EXPECT_EQ(subscribers.value().get().value(), 2);
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(nullptr, EndStream::Reset);
  EXPECT_EQ(subscribers.value().get().value(), 1);
  EXPECT_EQ(validation_result, nullptr);
  pumpDispatcher();
  ASSERT_NE(validation_result, nullptr);
  EXPECT_EQ(validation_result->status_, CacheEntryStatus::UpstreamReset);
  EXPECT_EQ(validation_result->http_source_, nullptr);
  reader_dispatcher->run(Event::Dispatcher::RunType::Block);
  EXPECT_EQ(body_deliveries, 0);

  // The independent hit must still receive its cached body and trailers after validation resets.
  consumeCallback(read_callback)(std::make_unique<Buffer::OwnedImpl>("abcde"), EndStream::More);
  reader_dispatcher->run(Event::Dispatcher::RunType::Block);
  ASSERT_EQ(body_deliveries, 1);
  EXPECT_EQ(subscribers.value().get().value(), 0);
  testing::StrictMock<MockFunction<void(Http::ResponseTrailerMapPtr, EndStream)>> trailers_cb;
  EXPECT_CALL(trailers_cb, Call(Pointee(IsSupersetOfHeaders(trailers)), EndStream::End));
  hit_result->http_source_->getTrailers(trailers_cb.AsStdFunction());
  reader_dispatcher->run(Event::Dispatcher::RunType::Block);

  // The cached entry remains available to ordinary hits, and a later request can retry validation.
  ActiveLookupResultPtr fresh_hit;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&](ActiveLookupResultPtr r) { fresh_hit = std::move(r); });
  pumpDispatcher();
  ASSERT_NE(fresh_hit, nullptr);
  EXPECT_EQ(fresh_hit->status_, CacheEntryStatus::Hit);
  EXPECT_EQ(fake_upstreams_.size(), 1);
  validation_result.reset();
  cache_sessions_->lookup(testLookupRequestWithNoCache("/a"),
                          [&](ActiveLookupResultPtr r) { validation_result = std::move(r); });
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 2);
  consumeCallback(fake_upstream_get_headers_callbacks_[1])(nullptr, EndStream::Reset);
  pumpDispatcher();
  ASSERT_NE(validation_result, nullptr);
  EXPECT_EQ(validation_result->status_, CacheEntryStatus::UpstreamReset);
  EXPECT_EQ(subscribers.value().get().value(), 0);
}

TEST_F(CacheSessionsTest, FreshnessBoundaryRequiresValidation) {
  const struct {
    std::string request_cache_control;
    std::string response_cache_control;
    int age;
    bool requires_validation;
  } test_cases[] = {
      {"", "public, max-age=0", 0, true},
      {"", "public, max-age=3600, s-maxage=0", 0, true},
      {"", "public, max-age=1000", 999, false},
      {"", "public, max-age=1000", 1000, true},
      {"", "public, max-age=1000", 1001, true},
      {"max-stale=0", "public, max-age=1000", 1000, true},
      {"max-stale=1", "public, max-age=1000", 1000, false},
      {"max-stale=1", "public, max-age=1000, must-revalidate", 1000, true},
      {"max-stale=1", "public, max-age=3600, s-maxage=1000", 1000, true},
  };
  for (const auto& test_case : test_cases) {
    SCOPED_TRACE(testing::Message()
                 << test_case.request_cache_control << "; " << test_case.response_cache_control
                 << "; age=" << test_case.age);
    auto headers = requestHeaders("/a");
    headers.addCopy("cache-control", test_case.request_cache_control);
    const auto lookup = testLookupRequest(headers);
    const Http::TestResponseHeaderMapImpl response_headers{
        {"cache-control", test_case.response_cache_control}, {"date", dateNow()}};
    EXPECT_EQ(test_case.requires_validation,
              lookup->requiresValidation(response_headers, std::chrono::seconds(test_case.age)));
  }
}

TEST_F(CacheSessionsTest, ExpiredAtExpiresHeaderRequiresValidation) {
  const auto lookup = testLookupRequest("/a");
  const Http::TestResponseHeaderMapImpl response_headers{{"expires", dateNow()},
                                                         {"date", dateNow()}};
  EXPECT_TRUE(lookup->requiresValidation(response_headers, std::chrono::seconds(0)));
}

TEST_F(CacheSessionsTest, ValidationReplacementKeepsQueuedBodyReadOnOriginalEntry) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(3);
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  ActiveLookupResultPtr hit_result, validation_result, later_result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&](ActiveLookupResultPtr r) { hit_result = std::move(r); });
  pumpDispatcher();
  // The session owns the entry's reader; the test only keeps a raw pointer to it.
  auto reader = std::make_unique<testing::StrictMock<MockCacheReader>>();
  MockCacheReader* original_reader = reader.get();
  auto cached_headers = cacheableResponseHeaders(5);
  cached_headers->setCopy(Http::CustomHeaders::get().Etag, "\"v1\"");
  consumeCallback(captured_lookup_callbacks_[0])(
      LookupResult{std::move(reader), std::move(cached_headers), nullptr,
                   ResponseMetadata{api_->timeSource().systemTime()}, 5});
  pumpDispatcher();
  ASSERT_THAT(hit_result, NotNull());
  EXPECT_EQ(hit_result->status_, CacheEntryStatus::Hit);
  testing::StrictMock<MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)>> headers_cb;
  EXPECT_CALL(headers_cb, Call(Pointee(HasHeader("etag", "\"v1\"")), EndStream::More));
  hit_result->http_source_->getHeaders(headers_cb.AsStdFunction());

  // A no-cache request starts a validation of the same entry.
  cache_sessions_->lookup(testLookupRequestWithNoCache("/a"),
                          [&](ActiveLookupResultPtr r) { validation_result = std::move(r); });
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 1);
  EXPECT_THAT(fake_upstream_sent_headers_[0], Pointee(HasHeader("if-none-match", "\"v1\"")));

  // The earlier hit asks for its body, which queues a read of the entry.
  testing::StrictMock<MockFunction<void(Buffer::InstancePtr, EndStream)>> body_cb;
  hit_result->http_source_->getBody(AdjustedByteRange(0, 5), body_cb.AsStdFunction());
  EXPECT_CALL(*original_reader, getBody(_, RangeIs(0, 5), _))
      .WillOnce([](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        cb(std::make_unique<Buffer::OwnedImpl>("abcde"), EndStream::More);
      });
  EXPECT_CALL(body_cb, Call(Pointee(BufferString("abcde")), EndStream::End));

  // Before that read runs, upstream answers the validation with a new response.
  std::shared_ptr<CacheProgressReceiver> progress;
  EXPECT_CALL(*mock_http_cache_,
              insert(_, KeyHasPath("/a"), Pointee(HasHeader("etag", "\"v2\"")), _, NotNull(), _))
      .WillOnce(
          [&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata, HttpSourcePtr,
              std::shared_ptr<CacheProgressReceiver> receiver) { progress = std::move(receiver); });
  auto new_headers = cacheableResponseHeaders(7);
  new_headers->setCopy(Http::CustomHeaders::get().Etag, "\"v2\"");
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*new_headers), EndStream::More);
  // The queued read is still served from the entry the hit was given.
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(&body_cb);

  // The validating request, and later requests, get the new response.
  ASSERT_THAT(progress, NotNull());
  progress->onHeadersInserted(std::make_unique<testing::StrictMock<MockCacheReader>>(),
                              Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*new_headers),
                              false);
  pumpDispatcher();
  ASSERT_THAT(validation_result, NotNull());
  EXPECT_EQ(validation_result->status_, CacheEntryStatus::Miss);
  testing::StrictMock<MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)>> new_headers_cb;
  EXPECT_CALL(new_headers_cb, Call(Pointee(HasHeader("etag", "\"v2\"")), EndStream::More)).Times(2);
  validation_result->http_source_->getHeaders(new_headers_cb.AsStdFunction());
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&](ActiveLookupResultPtr r) { later_result = std::move(r); });
  pumpDispatcher();
  ASSERT_THAT(later_result, NotNull());
  EXPECT_EQ(later_result->status_, CacheEntryStatus::Hit);
  later_result->http_source_->getHeaders(new_headers_cb.AsStdFunction());
  EXPECT_EQ(fake_upstreams_.size(), 1);
  auto subscribers = mock_factory_context_.server_factory_context_.store_.findGaugeByString(
      "cache.cache_sessions_subscribers.cache_label.mock_cache");
  ASSERT_TRUE(subscribers.has_value());
  EXPECT_EQ(subscribers.value().get().value(), 0);
}

TEST_P(CacheSessionsValidationTest, UncacheableValidationKeepsQueuedBodyReadOnOriginalEntry) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  EXPECT_CALL(*mock_http_cache_, updateHeaders).Times(0);
  EXPECT_CALL(*mock_http_cache_, insert).Times(0);
  ActiveLookupResultPtr hit_result, validation_result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&](ActiveLookupResultPtr r) { hit_result = std::move(r); });
  pumpDispatcher();
  // The session owns the entry's reader; the test only keeps a raw pointer to it.
  auto reader = std::make_unique<testing::StrictMock<MockCacheReader>>();
  MockCacheReader* original_reader = reader.get();
  auto cached_headers = cacheableResponseHeaders(5);
  cached_headers->setCopy(Http::CustomHeaders::get().Etag, "\"v1\"");
  consumeCallback(captured_lookup_callbacks_[0])(
      LookupResult{std::move(reader), std::move(cached_headers), nullptr,
                   ResponseMetadata{api_->timeSource().systemTime()}, 5});
  pumpDispatcher();
  ASSERT_THAT(hit_result, NotNull());
  EXPECT_EQ(hit_result->status_, CacheEntryStatus::Hit);
  testing::StrictMock<MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)>> headers_cb;
  EXPECT_CALL(headers_cb, Call(Pointee(HasHeader("etag", "\"v1\"")), EndStream::More));
  hit_result->http_source_->getHeaders(headers_cb.AsStdFunction());

  // A no-cache request starts a validation of the same entry.
  cache_sessions_->lookup(testLookupRequestWithNoCache("/a"),
                          [&](ActiveLookupResultPtr r) { validation_result = std::move(r); });
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 1);

  // The earlier hit asks for its body, which queues a read of the entry.
  testing::StrictMock<MockFunction<void(Buffer::InstancePtr, EndStream)>> body_cb;
  hit_result->http_source_->getBody(AdjustedByteRange(0, 5), body_cb.AsStdFunction());
  EXPECT_CALL(*original_reader, getBody(_, RangeIs(0, 5), _))
      .WillOnce([](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        cb(std::make_unique<Buffer::OwnedImpl>("abcde"), EndStream::More);
      });
  EXPECT_CALL(body_cb, Call(Pointee(BufferString("abcde")), EndStream::End));

  // Before that read runs, upstream answers 304, but the merged response can't be stored.
  const std::string validation_cache_control =
      GetParam() ? "public, max-age=60" : "private, max-age=60";
  EXPECT_CALL(*mock_cacheable_response_checker_,
              isCacheableResponse(HasHeader("cache-control", validation_cache_control)))
      .WillOnce(Return(GetParam()))
      .RetiresOnSaturation();
  auto validation_headers =
      std::make_unique<Http::TestResponseHeaderMapImpl>(Http::TestResponseHeaderMapImpl{
          {":status", "304"}, {"etag", "\"v1\""}, {"cache-control", validation_cache_control}});
  if (GetParam()) {
    validation_headers->addCopy("vary", "cookie");
  }
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(std::move(validation_headers),
                                                           EndStream::End);
  // The queued read is still served from the entry the hit was given.
  pumpDispatcher();
  Mock::VerifyAndClearExpectations(&body_cb);

  // The validating request fetches a full response instead.
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 2);
  EXPECT_THAT(fake_upstream_sent_headers_[1], Pointee(HasNoHeader("if-none-match")));
  EXPECT_THAT(validation_result, IsNull());
  EXPECT_CALL(*mock_cacheable_response_checker_, isCacheableResponse).WillOnce(Return(false));
  auto private_headers = cacheableResponseHeaders(5);
  private_headers->setCopy(Http::CustomHeaders::get().CacheControl, "private, max-age=60");
  consumeCallback(fake_upstream_get_headers_callbacks_[1])(std::move(private_headers),
                                                           EndStream::More);
  pumpDispatcher();
  ASSERT_THAT(validation_result, NotNull());
  EXPECT_EQ(validation_result->status_, CacheEntryStatus::Uncacheable);
  EXPECT_THAT(validation_result->http_source_, NotNull());
  EXPECT_EQ(fake_upstreams_.size(), 2);
  auto subscribers = mock_factory_context_.server_factory_context_.store_.findGaugeByString(
      "cache.cache_sessions_subscribers.cache_label.mock_cache");
  ASSERT_TRUE(subscribers.has_value());
  EXPECT_EQ(subscribers.value().get().value(), 0);
}

TEST_F(CacheSessionsTest, ValidationReplacementKeepsOriginalEntryForEarlierHit) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _)).Times(2);
  EXPECT_CALL(*mock_http_cache_, evict(_, KeyHasPath("/a")));
  ActiveLookupResultPtr hit_result, validation_result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&](ActiveLookupResultPtr r) { hit_result = std::move(r); });
  pumpDispatcher();
  // The session owns the entry's reader; the test only keeps a raw pointer to it.
  auto reader = std::make_unique<testing::StrictMock<MockCacheReader>>();
  MockCacheReader* original_reader = reader.get();
  EXPECT_CALL(*original_reader, getBody(_, RangeIs(0, 5), _))
      .WillOnce([](Event::Dispatcher&, AdjustedByteRange, GetBodyCallback&& cb) {
        cb(std::make_unique<Buffer::OwnedImpl>("abcde"), EndStream::More);
      });
  auto cached_headers = cacheableResponseHeaders(5);
  cached_headers->setCopy(Http::CustomHeaders::get().Etag, "\"v1\"");
  Http::TestResponseTrailerMapImpl cached_trailers{{"x-version", "v1"}};
  consumeCallback(captured_lookup_callbacks_[0])(
      LookupResult{std::move(reader), std::move(cached_headers),
                   Http::createHeaderMap<Http::ResponseTrailerMapImpl>(cached_trailers),
                   ResponseMetadata{api_->timeSource().systemTime()}, 5});
  pumpDispatcher();
  // The hit has its lookup result, but has not asked for headers yet.
  ASSERT_THAT(hit_result, NotNull());
  EXPECT_EQ(hit_result->status_, CacheEntryStatus::Hit);

  // A no-cache request validates the entry, and upstream answers with a new response.
  cache_sessions_->lookup(testLookupRequestWithNoCache("/a"),
                          [&](ActiveLookupResultPtr r) { validation_result = std::move(r); });
  pumpDispatcher();
  ASSERT_EQ(fake_upstream_get_headers_callbacks_.size(), 1);
  std::shared_ptr<CacheProgressReceiver> progress;
  EXPECT_CALL(*mock_http_cache_, insert(_, KeyHasPath("/a"), _, _, NotNull(), _))
      .WillOnce(
          [&](Event::Dispatcher&, Key, Http::ResponseHeaderMapPtr, ResponseMetadata, HttpSourcePtr,
              std::shared_ptr<CacheProgressReceiver> receiver) { progress = std::move(receiver); });
  auto new_headers = cacheableResponseHeaders(7);
  new_headers->setCopy(Http::CustomHeaders::get().Etag, "\"v2\"");
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(
      Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*new_headers), EndStream::More);
  pumpDispatcher();
  ASSERT_THAT(progress, NotNull());

  // The earlier hit still reads the headers, body and trailers of the entry it was given.
  testing::StrictMock<MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)>> headers_cb;
  EXPECT_CALL(headers_cb,
              Call(Pointee(AllOf(HasHeader("etag", "\"v1\""), HasHeader("content-length", "5"))),
                   EndStream::More));
  hit_result->http_source_->getHeaders(headers_cb.AsStdFunction());
  testing::StrictMock<MockFunction<void(Buffer::InstancePtr, EndStream)>> body_cb;
  EXPECT_CALL(body_cb, Call(Pointee(BufferString("abcde")), EndStream::More));
  hit_result->http_source_->getBody(AdjustedByteRange(0, 5), body_cb.AsStdFunction());
  pumpDispatcher();
  testing::StrictMock<MockFunction<void(Http::ResponseTrailerMapPtr, EndStream)>> trailers_cb;
  EXPECT_CALL(trailers_cb, Call(Pointee(IsSupersetOfHeaders(cached_trailers)), EndStream::End));
  hit_result->http_source_->getTrailers(trailers_cb.AsStdFunction());
  pumpDispatcher();

  // The validating request gets the new response.
  progress->onHeadersInserted(std::make_unique<testing::StrictMock<MockCacheReader>>(),
                              Http::createHeaderMap<Http::ResponseHeaderMapImpl>(*new_headers),
                              false);
  pumpDispatcher();
  ASSERT_THAT(validation_result, NotNull());
  EXPECT_EQ(validation_result->status_, CacheEntryStatus::Miss);
  testing::StrictMock<MockFunction<void(Http::ResponseHeaderMapPtr, EndStream)>> new_headers_cb;
  EXPECT_CALL(new_headers_cb,
              Call(Pointee(AllOf(HasHeader("etag", "\"v2\""), HasHeader("content-length", "7"))),
                   EndStream::More));
  validation_result->http_source_->getHeaders(new_headers_cb.AsStdFunction());
}

TEST_F(CacheSessionsTest, ExpiredSMaxageRequiresValidationEvenWhenRequestAllowsMaxStale) {
  auto headers = requestHeaders("/a");
  headers.addCopy("cache-control", "max-stale=500");
  ActiveLookupRequestPtr lookup = testLookupRequest(headers);
  Http::TestResponseHeaderMapImpl response_headers{{"cache-control", "s-maxage=1000"},
                                                   {"date", dateNow()}};
  // Age 1499s with s-maxage=1000 is 499s stale, which max-stale=500 would allow unless
  // s-maxage implies proxy-revalidate / no-stale.
  EXPECT_TRUE(lookup->requiresValidation(response_headers, std::chrono::seconds(1499)));
}

TEST_F(CacheSessionsTest, VaryHeaderInUpstreamResponseTreatedAsUncacheable) {
  EXPECT_CALL(*mock_http_cache_, lookup(LookupHasPath("/a"), _));
  EXPECT_CALL(*mock_http_cache_, touch(KeyHasPath("/a"), _));
  ActiveLookupResultPtr result;
  cache_sessions_->lookup(testLookupRequest("/a"),
                          [&result](ActiveLookupResultPtr r) { result = std::move(r); });
  pumpDispatcher();
  consumeCallback(captured_lookup_callbacks_[0])(LookupResult{});
  pumpDispatcher();
  ASSERT_THAT(fake_upstreams_.size(), Eq(1));
  ASSERT_THAT(fake_upstream_get_headers_callbacks_.size(), Eq(1));
  auto headers = cacheableResponseHeaders();
  headers->addCopy(Http::CustomHeaders::get().Vary, "accept");
  consumeCallback(fake_upstream_get_headers_callbacks_[0])(std::move(headers), EndStream::End);
  pumpDispatcher();
  ASSERT_THAT(result, NotNull());
  EXPECT_THAT(result->status_, Eq(CacheEntryStatus::Uncacheable));
}

// TODO: UpdateHeadersSkipSpecificHeaders
// TODO: Vary

} // namespace
} // namespace CacheV2
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
