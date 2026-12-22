#include <memory>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/stats/thread_local_store.h"
#include "source/server/admin/stats_request.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/stats_utility.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using testing::NiceMock;
using testing::StartsWith;

namespace Envoy {
namespace Server {

class StatsRequestTest : public testing::Test {
protected:
  StatsRequestTest() : pool_(symbol_table_), alloc_(symbol_table_), store_(alloc_) {
    store_.addSink(sink_);
    store_.initializeThreading(main_thread_dispatcher_, tls_);
  }

  ~StatsRequestTest() override {
    tls_.shutdownGlobalThreading();
    store_.shutdownThreading();
    tls_.shutdownThread();
  }

  std::unique_ptr<StatsRequest> makeRequest(bool used_only, StatsFormat format, StatsType type) {
    StatsParams params;
    params.used_only_ = used_only;
    params.type_ = type;
    params.format_ = format;
    return std::make_unique<StatsRequest>(store_, params, endpoints_helper_.cm_);
  }

  std::unique_ptr<StatsRequest> makeHiddenRequest(HiddenFlag hidden, StatsFormat format,
                                                  StatsType type) {
    StatsParams params;
    params.hidden_ = hidden;
    params.type_ = type;
    params.format_ = format;
    return std::make_unique<StatsRequest>(store_, params, endpoints_helper_.cm_);
  }

  // Executes a request, counting the chunks that were generated.
  uint32_t iterateChunks(StatsRequest& request, bool drain = true,
                         Http::Code expect_code = Http::Code::OK) {
    Http::TestResponseHeaderMapImpl response_headers;
    Http::Code code = request.start(response_headers);
    EXPECT_EQ(expect_code, code);
    if (code != Http::Code::OK) {
      return 0;
    }
    Buffer::OwnedImpl data;
    uint32_t num_chunks = 0;
    bool more = true;
    do {
      more = request.nextChunk(data);
      uint64_t size = data.length();
      if (size > 0) {
        ++num_chunks;
        if (drain) {
          data.drain(size);
        }
      }
    } while (more);
    return num_chunks;
  }

  // Executes a request, returning the rendered buffer as a string.
  std::string response(StatsRequest& request) {
    Http::TestResponseHeaderMapImpl response_headers;
    Http::Code code = request.start(response_headers);
    EXPECT_EQ(Http::Code::OK, code);
    Buffer::OwnedImpl data;
    while (request.nextChunk(data)) {
    }
    return data.toString();
  }

  Stats::StatName makeStatName(absl::string_view name) { return pool_.add(name); }

  Stats::SymbolTableImpl symbol_table_;
  Stats::StatNamePool pool_;
  Stats::Allocator alloc_;
  NiceMock<Stats::MockSink> sink_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  Stats::ThreadLocalStoreImpl store_;
  Upstream::PerEndpointMetricsTestHelper endpoints_helper_;
  Buffer::OwnedImpl response_;
};

TEST_F(StatsRequestTest, Empty) {
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
}

TEST_F(StatsRequestTest, OneCounter) {
  store_.rootScope()->counterFromStatName(makeStatName("foo"));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Counters)));
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Gauges)));
}

TEST_F(StatsRequestTest, OneGauge) {
  store_.rootScope()->gaugeFromStatName(makeStatName("foo"), Stats::Gauge::ImportMode::Accumulate);
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Gauges)));
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Counters)));
}

TEST_F(StatsRequestTest, OneHistogram) {
  store_.rootScope()->histogramFromStatName(makeStatName("foo"),
                                            Stats::Histogram::Unit::Milliseconds);
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Histograms)));
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Counters)));
}

TEST_F(StatsRequestTest, OneTextReadout) {
  store_.rootScope()->textReadoutFromStatName(makeStatName("foo"));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::TextReadouts)));
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Counters)));
}

TEST_F(StatsRequestTest, OneHostCounter) {
  auto& cluster = endpoints_helper_.makeCluster("mycluster", 0);
  endpoints_helper_.addHostSingleCounter(cluster);
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Counters)));

  // There's always a gauge due to the synthetic healthy gauge.
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Gauges)));

  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::TextReadouts)));
}

TEST_F(StatsRequestTest, OneHostGauge) {
  auto& cluster = endpoints_helper_.makeCluster("mycluster", 0);
  endpoints_helper_.addHostSingleGauge(cluster);
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Counters)));
  EXPECT_EQ(1, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::Gauges)));
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::TextReadouts)));
}

TEST_F(StatsRequestTest, OneScope) {
  Stats::ScopeSharedPtr scope = store_.createScope("foo");
  EXPECT_EQ(0, iterateChunks(*makeRequest(false, StatsFormat::Text, StatsType::All)));
}

TEST_F(StatsRequestTest, ManyStatsSmallChunkSize) {
  for (uint32_t i = 0; i < 100; ++i) {
    store_.rootScope()->counterFromStatName(makeStatName(absl::StrCat("foo", i)));
  }
  std::unique_ptr<StatsRequest> request = makeRequest(false, StatsFormat::Text, StatsType::All);
  request->setChunkSize(100);
  EXPECT_EQ(9, iterateChunks(*request));
}

TEST_F(StatsRequestTest, ManyStatsSmallChunkSizeNoDrain) {
  for (uint32_t i = 0; i < 100; ++i) {
    store_.rootScope()->counterFromStatName(makeStatName(absl::StrCat("foo", i)));
  }
  std::unique_ptr<StatsRequest> request = makeRequest(false, StatsFormat::Text, StatsType::All);
  request->setChunkSize(100);
  EXPECT_EQ(9, iterateChunks(*request, false));
}

TEST_F(StatsRequestTest, OneStatUsedOnly) {
  store_.rootScope()->counterFromStatName(makeStatName("foo"));
  EXPECT_EQ(0, iterateChunks(*makeRequest(true, StatsFormat::Text, StatsType::All)));
}

TEST_F(StatsRequestTest, OneStatHiddenExclude) {
  store_.rootScope()->gaugeFromStatName(makeStatName("foo"),
                                        Stats::Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(
      0, iterateChunks(*makeHiddenRequest(HiddenFlag::Exclude, StatsFormat::Text, StatsType::All)));
}

TEST_F(StatsRequestTest, OneStatHiddenShowOnly) {
  store_.rootScope()->gaugeFromStatName(makeStatName("foo"),
                                        Stats::Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(1, iterateChunks(
                   *makeHiddenRequest(HiddenFlag::ShowOnly, StatsFormat::Text, StatsType::All)));
}

TEST_F(StatsRequestTest, OneStatHiddenInclude) {
  store_.rootScope()->gaugeFromStatName(makeStatName("foo"),
                                        Stats::Gauge::ImportMode::HiddenAccumulate);
  EXPECT_EQ(
      1, iterateChunks(*makeHiddenRequest(HiddenFlag::Include, StatsFormat::Text, StatsType::All)));
}

TEST_F(StatsRequestTest, OneStatJson) {
  store_.rootScope()->counterFromStatName(makeStatName("foo"));
  EXPECT_THAT(response(*makeRequest(false, StatsFormat::Json, StatsType::All)), StartsWith("{"));
}

TEST_F(StatsRequestTest, OneStatPrometheus) {
  // Currently the rendering infrastructure does not support Prometheus -- that
  // gets rendered using a different code-path. This will be fixed at some
  // point, to make Prometheus consume less resource, and when that occurs this
  // test can exercise that.
  store_.rootScope()->counterFromStatName(makeStatName("foo"));
  EXPECT_ENVOY_BUG(iterateChunks(*makeRequest(false, StatsFormat::Prometheus, StatsType::All), true,
                                 Http::Code::BadRequest),
                   "reached Prometheus case in switch unexpectedly");
}

TEST_F(StatsRequestTest, ShouldShowMetric) {
  store_.rootScope()->counterFromStatName(makeStatName("foo"));
  store_.rootScope()->counterFromStatName(makeStatName("bar"));
  Buffer::OwnedImpl resp;

  {
    StatsParams params;
    params.parse("?filter=foo&format=text", resp);
    StatsRequest request(store_, params, endpoints_helper_.cm_);
    EXPECT_EQ("foo: 0\n", response(request));
  }
  {
    StatsParams params;
    params.parse("?filter=foo&invert_filter&format=text", resp);
    StatsRequest request(store_, params, endpoints_helper_.cm_);
    EXPECT_EQ("bar: 0\n", response(request));
  }
  {
    StatsParams params;
    params.parse("?format=text", resp);
    StatsRequest request(store_, params, endpoints_helper_.cm_);
    EXPECT_EQ("bar: 0\nfoo: 0\n", response(request));
  }
}

// Stats in an evictable scope can be evicted between chunks, while the request still holds
// pointers to the ones it has not rendered yet.
TEST_F(StatsRequestTest, EvictionBetweenChunks) {
  Stats::ScopeSharedPtr scope = store_.rootScope()->createScope("scope", /*evictable=*/true);
  for (uint32_t i = 0; i < 100; ++i) {
    scope->counterFromString(absl::StrCat("c", i));
  }
  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(100);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  Buffer::OwnedImpl data;
  ASSERT_TRUE(request->nextChunk(data));
  // The counters were never used, so this evicts them, freeing the ones that only the scope
  // referenced.
  store_.evictUnused();
  while (request->nextChunk(data)) {
  }
  EXPECT_THAT(data.toString(), testing::HasSubstr("scope.c99: 0"));
}

// Scopes with the same prefix share their stats, so the request visits each such stat once per
// scope, but holds it only once.
TEST_F(StatsRequestTest, OverlappingScopesHoldEachStatOnce) {
  Stats::ScopeSharedPtr scope1 = store_.createScope("scope");
  Stats::ScopeSharedPtr scope2 = store_.createScope("scope");
  Stats::Counter& counter = scope1->counterFromString("c");
  ASSERT_EQ(&counter, &scope2->counterFromString("c"));
  const uint32_t scope_refs = counter.use_count();

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  Buffer::OwnedImpl data;
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("scope.c: 0\n", data.toString());
  EXPECT_EQ(scope_refs + 1, counter.use_count());

  request.reset();
  EXPECT_EQ(scope_refs, counter.use_count());
}

} // namespace Server
} // namespace Envoy
