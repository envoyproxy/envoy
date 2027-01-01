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

// The request holds the scopes, so it takes no references to the stats of scopes that are not
// evictable.
TEST_F(StatsRequestTest, NonEvictableStatsAreNotHeldIndividually) {
  store_.rootScope()->counterFromString("workers.watchdog_miss");
  Stats::ScopeSharedPtr scope = store_.createScope("scope");
  Stats::Counter& c1 = scope->counterFromString("c1");
  Stats::Counter& c2 = scope->counterFromString("c2");
  const uint32_t c1_refs = c1.use_count();
  const uint32_t c2_refs = c2.use_count();

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  Buffer::OwnedImpl data;
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("scope.c1: 0\n", data.toString());
  EXPECT_EQ(c1_refs, c1.use_count());
  EXPECT_EQ(c2_refs, c2.use_count());

  // The request keeps the scope, and so its unrendered stats, alive after its owner releases it.
  scope.reset();
  while (request->nextChunk(data)) {
  }
  EXPECT_EQ("scope.c1: 0\nscope.c2: 0\nworkers.watchdog_miss: 0\n", data.toString());
}

// Scopes with the same prefix share their stats, so the request visits each such stat once per
// scope. Stats of an evictable scope are held once, and survive eviction, whether or not a scope
// that is not evictable has the same prefix.
TEST_F(StatsRequestTest, OverlappingEvictableScopesHoldEachStatOnce) {
  Stats::ScopeSharedPtr evictable1 = store_.rootScope()->createScope("scope", /*evictable=*/true);
  Stats::ScopeSharedPtr evictable2 = store_.rootScope()->createScope("scope", /*evictable=*/true);
  Stats::ScopeSharedPtr permanent = store_.createScope("scope");
  Stats::Counter& c1 = evictable1->counterFromString("c1");
  Stats::Counter& c2 = evictable1->counterFromString("c2");
  Stats::Counter& c3 = evictable1->counterFromString("c3");
  ASSERT_EQ(&c1, &evictable2->counterFromString("c1"));
  ASSERT_EQ(&c2, &evictable2->counterFromString("c2"));
  ASSERT_EQ(&c3, &permanent->counterFromString("c3"));
  const uint32_t c1_refs = c1.use_count();
  const uint32_t c2_refs = c2.use_count();

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  Buffer::OwnedImpl data;
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("scope.c1: 0\n", data.toString());
  EXPECT_EQ(c1_refs + 1, c1.use_count());
  EXPECT_EQ(c2_refs + 1, c2.use_count());

  store_.evictUnused();
  EXPECT_EQ(1, c2.use_count());
  while (request->nextChunk(data)) {
  }
  EXPECT_EQ("scope.c1: 0\nscope.c2: 0\nscope.c3: 0\n", data.toString());
}

// Completing a request releases held stats when nextChunk() returns false, before the request
// object itself is destroyed.
TEST_F(StatsRequestTest, ReleasesHeldStatsOnCompletion) {
  Stats::ScopeSharedPtr scope = store_.rootScope()->createScope("scope", /*evictable=*/true);
  Stats::Counter& counter = scope->counterFromString("c");
  Stats::Gauge& gauge = scope->gaugeFromString("g", Stats::Gauge::ImportMode::Accumulate);
  Stats::TextReadout& text_readout = scope->textReadoutFromString("t");
  Stats::Histogram& histogram =
      scope->histogramFromString("h", Stats::Histogram::Unit::Unspecified);
  const uint32_t counter_refs = counter.use_count();
  const uint32_t gauge_refs = gauge.use_count();
  const uint32_t text_refs = text_readout.use_count();
  const uint32_t histogram_refs = histogram.use_count();

  // Single-type request.
  {
    std::unique_ptr<StatsRequest> request =
        makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
    request->setChunkSize(1);
    Http::TestResponseHeaderMapImpl response_headers;
    ASSERT_EQ(Http::Code::OK, request->start(response_headers));
    Buffer::OwnedImpl data;
    while (request->nextChunk(data)) {
    }
    EXPECT_EQ(counter_refs, counter.use_count());
  }

  // All-types request across all phases.
  {
    std::unique_ptr<StatsRequest> request =
        makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::All);
    request->setChunkSize(1);
    Http::TestResponseHeaderMapImpl response_headers;
    ASSERT_EQ(Http::Code::OK, request->start(response_headers));
    Buffer::OwnedImpl data;
    while (request->nextChunk(data)) {
    }
    EXPECT_EQ(counter_refs, counter.use_count());
    EXPECT_EQ(gauge_refs, gauge.use_count());
    EXPECT_EQ(text_refs, text_readout.use_count());
    EXPECT_EQ(histogram_refs, histogram.use_count());
  }
}

// The stats of an evictable scope are released once they have all been rendered, rather than being
// held until the request completes.
TEST_F(StatsRequestTest, ReleasesHeldStatsOnceRendered) {
  Stats::ScopeSharedPtr scope = store_.rootScope()->createScope("scope", /*evictable=*/true);
  Stats::Counter& c1 = scope->counterFromString("c1");
  Stats::Counter& c2 = scope->counterFromString("c2");
  store_.rootScope()->counterFromString("zzz");
  const uint32_t c1_refs = c1.use_count();
  const uint32_t c2_refs = c2.use_count();

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  Buffer::OwnedImpl data;
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("scope.c1: 0\n", data.toString());
  EXPECT_EQ(c1_refs + 1, c1.use_count());
  EXPECT_EQ(c2_refs + 1, c2.use_count());

  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("scope.c1: 0\nscope.c2: 0\n", data.toString());
  EXPECT_EQ(c1_refs, c1.use_count());
  EXPECT_EQ(c2_refs, c2.use_count());
}

// The request drops each scope once it has rendered the scope's last stat.
TEST_F(StatsRequestTest, DropsScopesOnceRendered) {
  Stats::ScopeSharedPtr a = store_.createScope("a");
  Stats::ScopeSharedPtr b = store_.createScope("b");
  Stats::ScopeSharedPtr empty = store_.createScope("empty");
  a->counterFromString("c1");
  a->counterFromString("c2");
  b->counterFromString("c");
  store_.rootScope()->counterFromString("zzz");
  const std::weak_ptr<Stats::Scope> weak_a = a;
  const std::weak_ptr<Stats::Scope> weak_b = b;
  const std::weak_ptr<Stats::Scope> weak_empty = empty;

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  a.reset();
  b.reset();
  empty.reset();

  Buffer::OwnedImpl data;
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("a.c1: 0\n", data.toString());
  EXPECT_FALSE(weak_a.expired());
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("a.c1: 0\na.c2: 0\n", data.toString());
  EXPECT_TRUE(weak_a.expired());
  EXPECT_FALSE(weak_b.expired());
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_TRUE(weak_b.expired());
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("a.c1: 0\na.c2: 0\nb.c: 0\nzzz: 0\n", data.toString());
  EXPECT_TRUE(weak_empty.expired());
}

// The stats of a nested scope sort among those of its parent, so the nested scope can be dropped
// first even though the request visited the parent first.
TEST_F(StatsRequestTest, DropsNestedScopeBeforeParent) {
  Stats::ScopeSharedPtr parent = store_.createScope("a");
  Stats::ScopeSharedPtr nested = parent->createScope("b");
  parent->counterFromString("a");
  parent->counterFromString("z");
  nested->counterFromString("x");
  store_.rootScope()->counterFromString("zzz");
  const std::weak_ptr<Stats::Scope> weak_parent = parent;
  const std::weak_ptr<Stats::Scope> weak_nested = nested;

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  parent.reset();
  nested.reset();

  Buffer::OwnedImpl data;
  ASSERT_TRUE(request->nextChunk(data));
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("a.a: 0\na.b.x: 0\n", data.toString());
  EXPECT_TRUE(weak_nested.expired());
  EXPECT_FALSE(weak_parent.expired());
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("a.a: 0\na.b.x: 0\na.z: 0\n", data.toString());
  EXPECT_TRUE(weak_parent.expired());
}

// A stat with the same name as a scope replaces the scope in the map. If the request held the last
// reference to the scope, it must not drop it while iterating, as that holds the store's lock.
TEST_F(StatsRequestTest, DropsReplacedScope) {
  store_.rootScope()->counterFromString("foo");
  Stats::ScopeSharedPtr scope = store_.createScope("foo");
  const std::weak_ptr<Stats::Scope> weak_scope = scope;

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  scope.reset();
  Buffer::OwnedImpl data;
  while (request->nextChunk(data)) {
  }
  EXPECT_THAT(data.toString(), testing::HasSubstr("foo: 0\n"));
  EXPECT_TRUE(weak_scope.expired());
}

// When rendering all types, the scopes are listed again for each phase. A scope deleted during an
// earlier phase is not held for the later ones, and one created during it is included in them.
TEST_F(StatsRequestTest, ListsScopesForEachPhase) {
  auto make_scope = [this](const std::string& name) {
    Stats::ScopeSharedPtr scope = store_.createScope(name);
    scope->counterFromString("c");
    scope->textReadoutFromString("t").set("text");
    scope->histogramFromString("h", Stats::Histogram::Unit::Unspecified);
    return scope;
  };
  Stats::ScopeSharedPtr deleted = make_scope("deleted");
  Stats::ScopeSharedPtr kept = make_scope("kept");
  const std::weak_ptr<Stats::Scope> weak_deleted = deleted;

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::All);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  deleted.reset();

  Buffer::OwnedImpl data;
  EXPECT_FALSE(weak_deleted.expired());
  ASSERT_TRUE(request->nextChunk(data));
  EXPECT_EQ("deleted.t: \"text\"\n", data.toString());
  EXPECT_TRUE(weak_deleted.expired());
  Stats::ScopeSharedPtr created = make_scope("created");

  while (request->nextChunk(data)) {
  }
  EXPECT_EQ("deleted.t: \"text\"\n"
            "kept.t: \"text\"\n"
            "created.c: 0\n"
            "kept.c: 0\n"
            "created.h: No recorded values\n"
            "kept.h: No recorded values\n",
            data.toString());
}

#ifdef ENVOY_ADMIN_HTML
// The active HTML page fetches the stats from the browser, so it does not include any itself.
TEST_F(StatsRequestTest, ActiveHtmlOmitsStats) {
  Stats::ScopeSharedPtr scope = store_.createScope("scope");
  scope->counterFromString("c");
  scope->textReadoutFromString("t").set("text");
  scope->histogramFromString("h", Stats::Histogram::Unit::Unspecified);
  auto html_response = [this](StatsFormat format) {
    StatsParams params;
    params.format_ = format;
    StatsRequest request(store_, params, endpoints_helper_.cm_, []() {
      return Admin::UrlHandler{"/stats", "help", nullptr, false, false, {}};
    });
    return response(request);
  };
  EXPECT_THAT(html_response(StatsFormat::Html), testing::HasSubstr("scope.c"));
  EXPECT_THAT(html_response(StatsFormat::ActiveHtml), testing::Not(testing::HasSubstr("scope.")));
}
#endif

// Evictable stats of every type stay alive across chunks until rendered, and are released when the
// request completes.
TEST_F(StatsRequestTest, EvictionBetweenChunksAllTypes) {
  auto test_type = [this](StatsType type, const std::string& expected_last) {
    Stats::ScopeSharedPtr scope = store_.rootScope()->createScope("scope", /*evictable=*/true);
    for (uint32_t i = 0; i < 20; ++i) {
      switch (type) {
      case StatsType::TextReadouts:
        scope->textReadoutFromString(absl::StrCat("t", i));
        break;
      case StatsType::Counters:
        scope->counterFromString(absl::StrCat("c", i));
        break;
      case StatsType::Gauges:
        scope->gaugeFromString(absl::StrCat("g", i), Stats::Gauge::ImportMode::Accumulate);
        break;
      case StatsType::Histograms:
        scope->histogramFromString(absl::StrCat("h", i), Stats::Histogram::Unit::Unspecified);
        break;
      case StatsType::All:
        break;
      }
    }
    std::unique_ptr<StatsRequest> request =
        makeRequest(/*used_only=*/false, StatsFormat::Text, type);
    request->setChunkSize(32);
    Http::TestResponseHeaderMapImpl response_headers;
    ASSERT_EQ(Http::Code::OK, request->start(response_headers));
    Buffer::OwnedImpl data;
    ASSERT_TRUE(request->nextChunk(data));
    // Evict while the remaining stats of this type are held only by `request`.
    store_.evictUnused();
    while (request->nextChunk(data)) {
    }
    EXPECT_THAT(data.toString(), testing::HasSubstr(expected_last));
  };

  test_type(StatsType::TextReadouts, "scope.t19:");
  test_type(StatsType::Counters, "scope.c19: 0");
  test_type(StatsType::Gauges, "scope.g19: 0");
  test_type(StatsType::Histograms, "scope.h19:");
}

// A stat whose full name matches another scope's prefix overwrites the scope entry in `stat_map_`
// without leaking held references or unbalancing the pending-stat count.
TEST_F(StatsRequestTest, StatNameCollidingWithScopePrefix) {
  Stats::Counter& root_foo = store_.rootScope()->counterFromString("foo");
  Stats::ScopeSharedPtr foo_scope = store_.createScope("foo");
  foo_scope->counterFromString("bar");
  const uint32_t refs = root_foo.use_count();

  std::unique_ptr<StatsRequest> request =
      makeRequest(/*used_only=*/false, StatsFormat::Text, StatsType::Counters);
  request->setChunkSize(1);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  Buffer::OwnedImpl data;
  while (request->nextChunk(data)) {
  }
  EXPECT_THAT(data.toString(), testing::HasSubstr("foo: 0\n"));
  EXPECT_EQ(refs, root_foo.use_count());
}

} // namespace Server
} // namespace Envoy
