#include <algorithm>
#include <regex>
#include <string>

#include "source/common/common/regex.h"
#include "source/common/stats/custom_stat_namespaces_impl.h"
#include "source/common/stats/store_snapshot.h"
#include "source/common/stats/tag_producer_impl.h"
#include "source/common/stats/thread_local_store.h"
#include "source/server/admin/prometheus_stats.h"
#include "source/server/admin/stats_handler.h"
#include "source/server/admin/stats_request.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/server/admin_stream.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/server/admin/admin_instance.h"
#include "test/test_common/logging.h"
#include "test/test_common/real_threads_test_helper.h"
#include "test/test_common/stats_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_split.h"

using testing::_;
using testing::Combine;
using testing::HasSubstr;
using testing::InSequence;
using testing::Ref;
using testing::Return;
using testing::ReturnRef;
using testing::Values;
using testing::ValuesIn;

namespace Envoy {
namespace Server {

class StatsHandlerTest {
public:
  StatsHandlerTest() : pool_(symbol_table_), alloc_(symbol_table_) {
    store_ = std::make_unique<Stats::ThreadLocalStoreImpl>(alloc_);
    store_->addSink(sink_);
    store_->initializeThreading(main_thread_dispatcher_, tls_);
  }

  ~StatsHandlerTest() {
    tls_.shutdownGlobalThreading();
    store_->shutdownThreading();
    tls_.shutdownThread();
  }

  // Set buckets for tests.
  void setHistogramBucketSettings(const std::string& prefix, const std::vector<double>& buckets,
                                  std::optional<uint32_t> bins) {
    envoy::config::metrics::v3::StatsConfig config;
    auto& bucket_settings = *config.mutable_histogram_bucket_settings();

    envoy::config::metrics::v3::HistogramBucketSettings setting;
    setting.mutable_match()->set_prefix(prefix);
    setting.mutable_buckets()->Add(buckets.begin(), buckets.end());
    if (bins) {
      setting.mutable_bins()->set_value(*bins);
    }

    bucket_settings.Add(std::move(setting));
    store_->setHistogramSettings(std::make_unique<Stats::HistogramSettingsImpl>(config, context_));
  }

  using CodeResponse = std::pair<Http::Code, std::string>;

  /**
   * Issues a request for stat as json.
   *
   * @param used_only only include stats that have been written.
   * @param filter string interpreted as regex to filter stats
   * @return the Http Code and the response body as a string.
   */
  CodeResponse statsAsJsonHandler(const bool used_only, std::string filter = "") {
    std::string url = "stats?format=json";
    if (used_only) {
      url += "&usedonly";
    }
    absl::StrAppend(&url, filter);
    return handlerStats(url);
  }

  /**
   * Issues an admin request against the stats saved in store_.
   *
   * @param url the admin endpoint to query.
   * @return the Http Code and the response body as a string.
   */
  CodeResponse handlerStats(absl::string_view url, bool prometheus_endpoint = false) {
    NiceMock<MockInstance> instance;
    EXPECT_CALL(admin_stream_, getRequestHeaders()).WillRepeatedly(ReturnRef(request_headers_));
    EXPECT_CALL(instance, statsConfig()).WillRepeatedly(ReturnRef(stats_config_));
    EXPECT_CALL(stats_config_, flushOnAdmin()).WillRepeatedly(Return(false));
    ON_CALL(instance, stats()).WillByDefault(ReturnRef(*store_));
    ON_CALL(instance, clusterManager()).WillByDefault(ReturnRef(endpoints_helper_.cm_));
    EXPECT_CALL(instance, api()).WillRepeatedly(ReturnRef(api_));
    EXPECT_CALL(api_, customStatNamespaces()).WillRepeatedly(ReturnRef(custom_namespaces_));
    StatsHandler handler(instance);
    request_headers_.setPath(url);
    Admin::RequestPtr request = prometheus_endpoint ? handler.makePrometheusRequest(admin_stream_)
                                                    : handler.makeRequest(admin_stream_);
    Http::TestResponseHeaderMapImpl response_headers;
    Http::Code code = request->start(response_headers);
    Buffer::OwnedImpl data;
    while (request->nextChunk(data)) {
    }
    return std::make_pair(code, data.toString());
  }

  /**
   * Checks the presence and order of appearances of several fragments in a block of data.
   *
   * @param data the string to search
   * @param fragments ordered list of fragments to check.
   */
  void checkOrder(const absl::string_view& data, const std::vector<absl::string_view>& fragments) {
    size_t prev_pos = absl::string_view::npos;
    for (absl::string_view fragment : fragments) {
      size_t pos = data.find(fragment);
      EXPECT_NE(std::string::npos, pos) << fragment;
      if (prev_pos != absl::string_view::npos) {
        EXPECT_LT(prev_pos, pos) << fragment;
      }
      prev_pos = pos;
    }
  }

  Stats::StatName makeStat(absl::string_view name) { return pool_.add(name); }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::SymbolTableImpl symbol_table_;
  Stats::StatNamePool pool_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  NiceMock<Api::MockApi> api_;
  Upstream::PerEndpointMetricsTestHelper endpoints_helper_;
  Stats::Allocator alloc_;
  Stats::MockSink sink_;
  Stats::ThreadLocalStoreImplPtr store_;
  Stats::CustomStatNamespacesImpl custom_namespaces_;
  Http::TestRequestHeaderMapImpl request_headers_;
  MockAdminStream admin_stream_;
  Configuration::MockStatsConfig stats_config_;
};

class AdminStatsTest : public StatsHandlerTest, public testing::Test {
protected:
  void testInvertFilter(absl::string_view url, absl::string_view foo_match,
                        absl::string_view bar_match) {
    store_->counterFromString("cluster.foo.total").add(10);
    store_->counterFromString("cluster.bar.total").add(20);

    auto filtered = handlerStats(absl::StrCat(url, "&filter=foo"));
    EXPECT_THAT(filtered.second, HasSubstr(foo_match));
    EXPECT_THAT(filtered.second, Not(HasSubstr(bar_match)));

    auto inverted = handlerStats(absl::StrCat(url, "&filter=foo&invert_filter"));
    EXPECT_THAT(inverted.second, Not(HasSubstr(foo_match)));
    EXPECT_THAT(inverted.second, HasSubstr(bar_match));

    auto all = handlerStats(url);
    EXPECT_THAT(all.second, HasSubstr(foo_match));
    EXPECT_THAT(all.second, HasSubstr(bar_match));
  }
};

TEST_F(AdminStatsTest, HandlerStatsInvalidFormat) {
  const std::string url = "/stats?format=blergh";
  const CodeResponse code_response(handlerStats(url));
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_EQ("usage: /stats?format=(html|active-html|json|prometheus|text)\n\n",
            code_response.second);
}

TEST_F(AdminStatsTest, HandlerStatsPlainText) {
  const std::string url = "/stats";
  Buffer::OwnedImpl data, used_data;

  Stats::Counter& c1 = store_->counterFromString("c1");
  Stats::Counter& c2 = store_->counterFromString("c2");

  c1.add(10);
  c2.add(20);

  Stats::TextReadout& t = store_->textReadoutFromString("t");
  t.set("hello world");

  endpoints_helper_.makeCluster("mycluster", 1);

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  Stats::Histogram& h2 = store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 200, _));
  h1.recordValue(200);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h2), 100, _));
  h2.recordValue(100);

  store_->mergeHistograms([]() -> void {});

  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  constexpr char expected[] = "t: \"hello world\"\n"
                              "c1: 10\n"
                              "c2: 20\n"
                              "cluster.mycluster.endpoint.127.0.0.1_80.c1: 11\n"
                              "cluster.mycluster.endpoint.127.0.0.1_80.c2: 12\n"
                              "cluster.mycluster.endpoint.127.0.0.1_80.g1: 13\n"
                              "cluster.mycluster.endpoint.127.0.0.1_80.g2: 14\n"
                              "cluster.mycluster.endpoint.127.0.0.1_80.healthy: 1\n"
                              "h1: P0(205,205) P25(205,205) P50(205,205) P75(205,205) "
                              "P90(205,205) P95(205,205) P99(205,205) P99.5(205,205) "
                              "P99.9(205,205) P100(205,205)\n"
                              "h2: P0(105,105) P25(105,105) P50(105,105) P75(105,105) "
                              "P90(105,105) P95(105,105) P99(105,105) P99.5(105,105) "
                              "P99.9(105,105) P100(105,105)\n";
  EXPECT_EQ(expected, code_response.second);
}

#ifdef ENVOY_ADMIN_HTML
TEST_F(AdminStatsTest, HandlerStatsHtml) {
  InSequence s;
  store_->initializeThreading(main_thread_dispatcher_, tls_);

  store_->rootScope()->counterFromStatName(makeStat("foo.c0")).add(0);
  Stats::ScopeSharedPtr scope0 = store_->createScope("");
  store_->rootScope()->counterFromStatName(makeStat("foo.c1")).add(1);
  Stats::ScopeSharedPtr scope = store_->createScope("scope");
  scope->gaugeFromStatName(makeStat("g2"), Stats::Gauge::ImportMode::Accumulate).set(2);
  Stats::ScopeSharedPtr scope2 = store_->createScope("scope1.scope2");
  scope2->textReadoutFromStatName(makeStat("t3")).set("text readout value");
  scope2->counterFromStatName(makeStat("unset"));

  auto test = [this](absl::string_view params, const std::vector<std::string>& expected,
                     const std::vector<std::string>& not_expected) {
    std::string url = absl::StrCat("/stats?format=html", params);
    CodeResponse code_response = handlerStats(url);
    EXPECT_EQ(Http::Code::OK, code_response.first);
    for (const std::string& expect : expected) {
      EXPECT_THAT(code_response.second, HasSubstr(expect)) << "params=" << params;
    }
    for (const std::string& not_expect : not_expected) {
      EXPECT_THAT(code_response.second, Not(HasSubstr(not_expect))) << "params=" << params;
    }
  };
  test("",
       {"foo.c0: 0", "foo.c1: 1", "scope.g2: 2", "scope1.scope2.unset: 0", // expected
        "scope1.scope2.t3: \"text readout value\"", "No Histograms found"},
       {"No TextReadouts found"});                   // not expected
  test("&type=Counters", {"foo.c0: 0", "foo.c1: 1"}, // expected
       {"No Histograms found", "scope.g2: 2"});      // not expected
  test("&usedonly", {"foo.c0: 0", "foo.c1: 1"},      // expected
       {"scope1.scope2.unset"});                     // not expected
}

// Stat names may contain downstream-controlled bytes, so every place a stat name
// is written into the HTML stats page must be escaped.
TEST_F(AdminStatsTest, HandlerStatsHtmlSanitizesNames) {
  const std::string payload = "</script><script>alert(1)</script>";
  const std::string html_escaped = "&lt;/script&gt;&lt;script&gt;alert(1)&lt;/script&gt;";

  store_->counterFromString(absl::StrCat("counter", payload)).add(1);
  store_->gaugeFromString(absl::StrCat("gauge", payload), Stats::Gauge::ImportMode::Accumulate)
      .set(2);
  store_->textReadoutFromString(absl::StrCat("text", payload)).set(payload);
  endpoints_helper_.makeCluster(absl::StrCat("cluster", payload), 1);
  Stats::Histogram& h = store_->histogramFromString(absl::StrCat("histogram", payload),
                                                    Stats::Histogram::Unit::Unspecified);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h), 200, _));
  h.recordValue(200);
  store_->mergeHistograms([]() -> void {});

  const std::vector<std::string> expected_names = {
      absl::StrCat("counter", html_escaped, ": 1"),
      absl::StrCat("gauge", html_escaped, ": 2"),
      absl::StrCat("text", html_escaped, ": \"", html_escaped, "\""),
      absl::StrCat("cluster.cluster", html_escaped, ".endpoint.127.0.0.1_80.c1: 11"),
      absl::StrCat("histogram", html_escaped),
  };
  for (absl::string_view buckets :
       {"", "&histogram_buckets=summary", "&histogram_buckets=cumulative",
        "&histogram_buckets=disjoint", "&histogram_buckets=detailed"}) {
    CodeResponse code_response = handlerStats(absl::StrCat("/stats?format=html", buckets));
    EXPECT_EQ(Http::Code::OK, code_response.first);
    EXPECT_THAT(code_response.second, Not(HasSubstr(payload))) << buckets;
    for (const std::string& expected : expected_names) {
      EXPECT_THAT(code_response.second, HasSubstr(expected)) << buckets;
    }
  }
}
#endif

TEST_F(AdminStatsTest, HandlerStatsPlainTextHistogramBucketsCumulative) {
  const std::string url = "/stats?histogram_buckets=cumulative";

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 300, _));
  h1.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ("h1: B0.5(0,0) B1(0,0) B5(0,0) B10(0,0) B25(0,0) B50(0,0) B100(0,0) B250(0,0) "
            "B500(1,1) B1000(1,1) B2500(1,1) B5000(1,1) B10000(1,1) B30000(1,1) B60000(1,1) "
            "B300000(1,1) B600000(1,1) B1.8e+06(1,1) B3.6e+06(1,1)\n",
            code_response.second);
}

class AdminStatsFilterTest : public StatsHandlerTest, public testing::Test {
protected:
};

TEST_F(AdminStatsFilterTest, HandlerStatsPlainTextHistogramBucketsDisjoint) {
  const std::string url = "/stats?histogram_buckets=disjoint";

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  Stats::Histogram& h2 = store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 200, _));
  h1.recordValue(200);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 300, _));
  h1.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 300, _));
  h1.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ("h1: B0.5(0,0) B1(0,0) B5(0,0) B10(0,0) B25(0,0) B50(0,0) B100(0,0) B250(0,1) "
            "B500(1,2) B1000(0,0) B2500(0,0) B5000(0,0) B10000(0,0) B30000(0,0) B60000(0,0) "
            "B300000(0,0) B600000(0,0) B1.8e+06(0,0) B3.6e+06(0,0)\nh2: No recorded values\n",
            code_response.second);

  code_response = handlerStats(url + "&usedonly");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ("h1: B0.5(0,0) B1(0,0) B5(0,0) B10(0,0) B25(0,0) B50(0,0) B100(0,0) B250(0,1) "
            "B500(1,2) B1000(0,0) B2500(0,0) B5000(0,0) B10000(0,0) B30000(0,0) B60000(0,0) "
            "B300000(0,0) B600000(0,0) B1.8e+06(0,0) B3.6e+06(0,0)\n",
            code_response.second);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h2), 300, _));
  h2.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  code_response = handlerStats(url + "&usedonly&filter=h2");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ("h2: B0.5(0,0) B1(0,0) B5(0,0) B10(0,0) B25(0,0) B50(0,0) B100(0,0) B250(0,0) "
            "B500(1,1) B1000(0,0) B2500(0,0) B5000(0,0) B10000(0,0) B30000(0,0) B60000(0,0) "
            "B300000(0,0) B600000(0,0) B1.8e+06(0,0) B3.6e+06(0,0)\n",
            code_response.second);
}

TEST_F(AdminStatsTest, HandlerStatsPlainTextHistogramBucketsInvalid) {
  const std::string url = "/stats?histogram_buckets=invalid_input";
  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_EQ(
      "usage: /stats?histogram_buckets=(cumulative|disjoint|detailed|summary|prometheusnative)\n",
      code_response.second);
}

TEST_F(AdminStatsTest, HandlerStatsNativeHistogramRequiresPrometheus) {
  // Native histograms require protobuf format; text format should return 400
  const std::string url = "/stats?histogram_buckets=prometheusnative";
  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_EQ(code_response.second, "Invalid histogram_buckets type for non prometheus stats type");
}

TEST_F(AdminStatsTest, HandlerStatsNativeHistogramRequiresPrometheusProtobuf) {
  // Native histograms require protobuf format; text format should return 400
  const std::string url = "/stats?format=prometheus&histogram_buckets=prometheusnative";
  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_EQ(
      code_response.second,
      "unsupported prometheusnative histogram type when not using protobuf exposition format");
}

TEST_F(AdminStatsTest, HandlerStatsJsonNoHistograms) {
  const std::string url = "/stats?format=json&usedonly";

  Stats::Counter& c1 = store_->counterFromString("c1");

  c1.add(10);

  store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);

  store_->mergeHistograms([]() -> void {});

  const std::string expected_json = R"EOF({"stats": [{"name":"c1", "value":10}]})EOF";

  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_THAT(expected_json, JsonStringEq(code_response.second));

  code_response = handlerStats(url + "&histogram_buckets=cumulative");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_THAT(expected_json, JsonStringEq(code_response.second));

  code_response = handlerStats(url + "&histogram_buckets=disjoint");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_THAT(expected_json, JsonStringEq(code_response.second));
}

TEST_F(AdminStatsFilterTest, HandlerStatsJsonHistogramBucketsCumulative) {
  const std::string url = "/stats?histogram_buckets=cumulative&format=json";
  // Set h as prefix to match both histograms.
  setHistogramBucketSettings("h", {1, 2, 3, 4}, {});

  Stats::Counter& c1 = store_->counterFromString("c1");

  c1.add(10);

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 1, _));
  h1.recordValue(1);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 2, _));
  h1.recordValue(2);

  store_->mergeHistograms([]() -> void {});

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 2, _));
  h1.recordValue(2);

  store_->mergeHistograms([]() -> void {});

  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);

  const std::string expected_json = R"EOF({
    "stats": [
        {"name":"c1", "value":10},
        {
            "histograms": [
                {
                    "name": "h1", "buckets": [
                        {"upper_bound":1, "interval":0, "cumulative":1},
                        {"upper_bound":2, "interval":1, "cumulative":3},
                        {"upper_bound":3, "interval":1, "cumulative":3},
                        {"upper_bound":4, "interval":1, "cumulative":3}
                    ]
                },
                {
                    "name": "h2", "buckets": [
                        {"upper_bound":1, "interval":0, "cumulative":0},
                        {"upper_bound":2, "interval":0, "cumulative":0},
                        {"upper_bound":3, "interval":0, "cumulative":0},
                        {"upper_bound":4, "interval":0, "cumulative":0}
                    ]
                }
            ]
        }
    ]
})EOF";

  EXPECT_THAT(expected_json, JsonStringEq(code_response.second));

  code_response = handlerStats(url + "&usedonly");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_json_used = R"EOF({
    "stats": [
        {"name":"c1", "value":10},
        {
            "histograms": [
                {
                    "name": "h1", "buckets": [
                        {"upper_bound":1, "interval":0, "cumulative":1},
                        {"upper_bound":2, "interval":1, "cumulative":3},
                        {"upper_bound":3, "interval":1, "cumulative":3},
                        {"upper_bound":4, "interval":1, "cumulative":3}
                    ]
                }
            ]
        }
    ]
})EOF";

  EXPECT_THAT(expected_json_used, JsonStringEq(code_response.second));

  code_response = handlerStats(url + "&usedonly&filter=h1");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_json_used_and_filter = R"EOF({
    "stats": [
        {
            "histograms": [
                {
                    "name": "h1", "buckets": [
                        {"upper_bound":1, "interval":0, "cumulative":1},
                        {"upper_bound":2, "interval":1, "cumulative":3},
                        {"upper_bound":3, "interval":1, "cumulative":3},
                        {"upper_bound":4, "interval":1, "cumulative":3}
                    ]
                }
            ]
        }
    ]
})EOF";

  EXPECT_THAT(expected_json_used_and_filter, JsonStringEq(code_response.second));
}

TEST_F(AdminStatsFilterTest, HandlerStatsJsonHiddenGauges) {
  // Test that hidden=include shows all hidden and non hidden values.
  const std::string url_hidden_include = "/stats?gauges&format=json&hidden=include";

  Stats::Gauge& g1 =
      store_->gaugeFromString("hiddenG1", Stats::Gauge::ImportMode::HiddenAccumulate);
  g1.inc();

  Stats::Gauge& g2 = store_->gaugeFromString("nonHiddenG2", Stats::Gauge::ImportMode::Accumulate);
  g2.add(2);

  CodeResponse code_response = handlerStats(url_hidden_include);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_json_hidden_include = R"EOF({
    "stats": [
        {"name":"hiddenG1", "value":1},
        {"name":"nonHiddenG2", "value":2},
    ]
})EOF";
  EXPECT_THAT(expected_json_hidden_include, JsonStringEq(code_response.second));

  // Test that hidden-only will not show non-hidden gauges.
  const std::string url_hidden_show_only = "/stats?gauges&format=json&hidden=only";

  code_response = handlerStats(url_hidden_show_only);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_json_hidden_show_only = R"EOF({
    "stats": [
        {"name":"hiddenG1", "value":1},
    ]
})EOF";
  EXPECT_THAT(expected_json_hidden_show_only, JsonStringEq(code_response.second));

  // Test that hidden=exclude will not show hidden gauges.
  const std::string url_hidden_exclude = "/stats?gauges&format=json&hidden=exclude";

  code_response = handlerStats(url_hidden_exclude);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_json_hidden_exclude = R"EOF({
    "stats": [
        {"name":"nonHiddenG2", "value":2},
    ]
})EOF";

  EXPECT_THAT(expected_json_hidden_exclude, JsonStringEq(code_response.second));
}

TEST_F(AdminStatsFilterTest, HandlerStatsHiddenInvalid) {
  // Test that hidden=(bad inputs) returns error.
  const std::string url_hidden_bad_input = "/stats?gauges&format=json&hidden=foo";

  CodeResponse code_response = handlerStats(url_hidden_bad_input);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_EQ("usage: /stats?hidden=(include|only|exclude)\n\n", code_response.second);
}

TEST_F(AdminStatsFilterTest, HandlerStatsJsonHistogramBucketsDisjoint) {
  const std::string url = "/stats?histogram_buckets=disjoint&format=json";
  // Set h as prefix to match both histograms.
  setHistogramBucketSettings("h", {1, 2, 3, 4}, 1);

  Stats::Counter& c1 = store_->counterFromString("c1");

  c1.add(10);

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 1, _));
  h1.recordValue(1);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 2, _));
  h1.recordValue(2);

  store_->mergeHistograms([]() -> void {});

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 2, _));
  h1.recordValue(2);

  store_->mergeHistograms([]() -> void {});

  CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);

  const std::string expected_json = R"EOF({
    "stats": [
        {"name":"c1", "value":10},
        {
            "histograms": [
                {
                    "name": "h1", "buckets": [
                        {"upper_bound":1,"interval":0,"cumulative":1},
                        {"upper_bound":2,"interval":1,"cumulative":2},
                        {"upper_bound":3,"interval":0,"cumulative":0},
                        {"upper_bound":4,"interval":0,"cumulative":0}
                    ]
                },
                {
                    "name": "h2", "buckets": [
                        {"upper_bound":1, "interval":0, "cumulative":0},
                        {"upper_bound":2, "interval":0, "cumulative":0},
                        {"upper_bound":3, "interval":0, "cumulative":0},
                        {"upper_bound":4, "interval":0, "cumulative":0}
                    ]
                }
            ]
        }
    ]
})EOF";

  EXPECT_THAT(expected_json, JsonStringEq(code_response.second));

  code_response = handlerStats(url + "&usedonly");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_json_used = R"EOF({
    "stats": [
        {"name":"c1", "value":10},
        {
            "histograms": [
                {
                    "name": "h1", "buckets": [
                        {"upper_bound":1,"interval":0,"cumulative":1},
                        {"upper_bound":2,"interval":1,"cumulative":2},
                        {"upper_bound":3,"interval":0,"cumulative":0},
                        {"upper_bound":4,"interval":0,"cumulative":0}
                    ]
                }
            ]
        }
    ]
})EOF";

  EXPECT_THAT(expected_json_used, JsonStringEq(code_response.second));

  code_response = handlerStats(url + "&usedonly&filter=h1");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_json_used_and_filter = R"EOF({
    "stats": [
        {
            "histograms": [
                {
                    "name": "h1", "buckets": [
                        {"upper_bound":1,"interval":0,"cumulative":1},
                        {"upper_bound":2,"interval":1,"cumulative":2},
                        {"upper_bound":3,"interval":0,"cumulative":0},
                        {"upper_bound":4,"interval":0,"cumulative":0}
                    ]
                }
            ]
        }
    ]
})EOF";

  EXPECT_THAT(expected_json_used_and_filter, JsonStringEq(code_response.second));
}

TEST_F(AdminStatsTest, HandlerStatsJson) {
  const std::string url = "/stats?format=json";

  Stats::Counter& c1 = store_->counterFromString("c1");
  Stats::Counter& c2 = store_->counterFromString("c2");

  c1.add(10);
  c2.add(20);

  endpoints_helper_.makeCluster("mycluster", 1);

  Stats::TextReadout& t = store_->textReadoutFromString("t");
  t.set("hello world");

  Stats::Histogram& h = store_->histogramFromString("h", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h), 200, _));
  h.recordValue(200);

  store_->mergeHistograms([]() -> void {});

  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);

  const std::string expected_json_old = R"EOF({
    "stats": [
        {
            "name":"t",
            "value":"hello world"
        },
        {
            "name":"c1",
            "value":10
        },
        {
            "name":"c2",
            "value":20
        },
        {
           "name":"cluster.mycluster.endpoint.127.0.0.1_80.c1",
           "value":11
        },
        {
           "name":"cluster.mycluster.endpoint.127.0.0.1_80.c2",
           "value":12
        },
        {
           "name":"cluster.mycluster.endpoint.127.0.0.1_80.g1",
           "value":13
        },
        {
           "name":"cluster.mycluster.endpoint.127.0.0.1_80.g2",
           "value":14
        },
        {
           "name":"cluster.mycluster.endpoint.127.0.0.1_80.healthy",
           "value":1
        },
        {
            "histograms": {
                "supported_quantiles": [
                    0.0,
                    25.0,
                    50.0,
                    75.0,
                    90.0,
                    95.0,
                    99.0,
                    99.5,
                    99.9,
                    100.0
                ],
                "computed_quantiles": [
                    {
                        "name":"h",
                        "values": [
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            },
                            {
                                "cumulative":205,
                                "interval":205
                            }
                        ]
                    }
                ]
            }
        }
    ]
})EOF";

  EXPECT_THAT(expected_json_old, JsonStringEq(code_response.second));
}

TEST_F(AdminStatsTest, StatsAsJson) {
  InSequence s;

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  Stats::Histogram& h2 = store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 200, _));
  h1.recordValue(200);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h2), 100, _));
  h2.recordValue(100);

  store_->mergeHistograms([]() -> void {});

  // Again record a new value in h1 so that it has both interval and cumulative values.
  // h2 should only have cumulative values.
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 100, _));
  h1.recordValue(100);

  store_->mergeHistograms([]() -> void {});
  const std::string actual_json = statsAsJsonHandler(false).second;

  const std::string expected_json = R"EOF({
    "stats": [
        {
            "histograms": {
                "supported_quantiles": [
                    0,
                    25,
                    50,
                    75,
                    90,
                    95,
                    99,
                    99.5,
                    99.9,
                    100
                ],
                "computed_quantiles": [
                    {
                        "name": "h1",
                        "values": [
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            }
                        ]
                    },
                    {
                        "name": "h2",
                        "values": [
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            },
                            {
                                "interval": null,
                                "cumulative": 105
                            }
                        ]
                    }
                ]
            }
        }
    ]
})EOF";

  EXPECT_THAT(expected_json, JsonStringEq(actual_json));
}

TEST_F(AdminStatsTest, UsedOnlyStatsAsJson) {
  InSequence s;

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  Stats::Histogram& h2 = store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);

  EXPECT_EQ("h1", h1.name());
  EXPECT_EQ("h2", h2.name());

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 200, _));
  h1.recordValue(200);

  store_->mergeHistograms([]() -> void {});

  // Again record a new value in h1 so that it has both interval and cumulative values.
  // h2 should only have cumulative values.
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 100, _));
  h1.recordValue(100);

  store_->mergeHistograms([]() -> void {});
  const std::string actual_json = statsAsJsonHandler(true).second;

  // Expected JSON should not have h2 values as it is not used.
  const std::string expected_json = R"EOF({
    "stats": [
        {
            "histograms": {
                "supported_quantiles": [
                    0,
                    25,
                    50,
                    75,
                    90,
                    95,
                    99,
                    99.5,
                    99.9,
                    100
                ],
                "computed_quantiles": [
                    {
                        "name": "h1",
                        "values": [
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            }
                        ]
                    }
                ]
            }
        }
    ]
})EOF";

  EXPECT_THAT(expected_json, JsonStringEq(actual_json));
}

TEST_F(AdminStatsFilterTest, StatsAsJsonFilterString) {
  InSequence s;

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  Stats::Histogram& h2 = store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 200, _));
  h1.recordValue(200);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h2), 100, _));
  h2.recordValue(100);

  store_->mergeHistograms([]() -> void {});

  // Again record a new value in h1 so that it has both interval and cumulative values.
  // h2 should only have cumulative values.
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 100, _));
  h1.recordValue(100);

  store_->mergeHistograms([]() -> void {});
  const std::string actual_json = statsAsJsonHandler(false, "&filter=[a-z]1").second;

  // Because this is a filter case, we don't expect to see any stats except for those containing
  // "h1" in their name.
  const std::string expected_json = R"EOF({
    "stats": [
        {
            "histograms": {
                "supported_quantiles": [
                    0,
                    25,
                    50,
                    75,
                    90,
                    95,
                    99,
                    99.5,
                    99.9,
                    100
                ],
                "computed_quantiles": [
                    {
                        "name": "h1",
                        "values": [
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            }
                        ]
                    }
                ]
            }
        }
    ]
})EOF";

  EXPECT_THAT(expected_json, JsonStringEq(actual_json));
}

TEST_F(AdminStatsFilterTest, UsedOnlyStatsAsJsonFilterString) {
  InSequence s;

  Stats::Histogram& h1 = store_->histogramFromString(
      "h1_matches", Stats::Histogram::Unit::Unspecified); // Will match, be used, and print
  Stats::Histogram& h2 = store_->histogramFromString(
      "h2_matches", Stats::Histogram::Unit::Unspecified); // Will match but not be used
  Stats::Histogram& h3 = store_->histogramFromString(
      "h3_not", Stats::Histogram::Unit::Unspecified); // Will be used but not match

  EXPECT_EQ("h1_matches", h1.name());
  EXPECT_EQ("h2_matches", h2.name());
  EXPECT_EQ("h3_not", h3.name());

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 200, _));
  h1.recordValue(200);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h3), 200, _));
  h3.recordValue(200);

  store_->mergeHistograms([]() -> void {});

  // Again record a new value in h1 and h3 so that they have both interval and cumulative values.
  // h2 should only have cumulative values.
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 100, _));
  h1.recordValue(100);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(h3), 100, _));
  h3.recordValue(100);

  store_->mergeHistograms([]() -> void {});
  const std::string actual_json = statsAsJsonHandler(true, "&filter=h[12]&safe").second;

  // Expected JSON should not have h2 values as it is not used, and should not have h3 values as
  // they are used but do not match.
  const std::string expected_json = R"EOF({
    "stats": [
        {
            "histograms": {
                "supported_quantiles": [
                    0,
                    25,
                    50,
                    75,
                    90,
                    95,
                    99,
                    99.5,
                    99.9,
                    100
                ],
                "computed_quantiles": [
                    {
                        "name": "h1_matches",
                        "values": [
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 105
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            },
                            {
                                "interval": 105,
                                "cumulative": 205
                            }
                        ]
                    }
                ]
            }
        }
    ]
})EOF";

  EXPECT_THAT(expected_json, JsonStringEq(actual_json));
}

TEST_F(AdminStatsTest, SortedCountersAndGauges) {
  // Check counters and gauges are co-mingled in sorted order in the admin output.
  store_->gaugeFromString("s4", Stats::Gauge::ImportMode::Accumulate);
  store_->counterFromString("s3");
  store_->counterFromString("s1");
  store_->gaugeFromString("s2", Stats::Gauge::ImportMode::Accumulate);
  for (absl::string_view url : {"/stats", "/stats?format=json"}) {
    const CodeResponse code_response = handlerStats(url);
    ASSERT_EQ(Http::Code::OK, code_response.first);
    checkOrder(code_response.second, {"s1", "s2", "s3", "s4"});
  }
}

TEST_F(AdminStatsTest, SortedScopes) {
  // Check counters and gauges are co-mingled in sorted order in the admin output.
  store_->counterFromString("a");
  store_->counterFromString("z");
  Stats::ScopeSharedPtr scope = store_->createScope("scope");
  scope->counterFromString("r");
  scope->counterFromString("s");
  scope->counterFromString("t");
  Stats::ScopeSharedPtr subscope = scope->createScope("subscope");
  subscope->counterFromString("x");
  for (absl::string_view url : {"/stats", "/stats?format=json"}) {
    CodeResponse code_response = handlerStats(url);
    ASSERT_EQ(Http::Code::OK, code_response.first);
    checkOrder(code_response.second,
               {"a", "scope.r", "scope.s", "scope.subscope.x", "scope.t", "z"});
  }
}

TEST_F(AdminStatsTest, SortedTextReadouts) {
  // Check counters and gauges are co-mingled in sorted order in the admin output.
  store_->textReadoutFromString("t4");
  store_->textReadoutFromString("t3");
  store_->textReadoutFromString("t1");
  store_->textReadoutFromString("t2");
  for (absl::string_view url : {"/stats", "/stats?format=json"}) {
    const CodeResponse code_response = handlerStats(url);
    ASSERT_EQ(Http::Code::OK, code_response.first);
    checkOrder(code_response.second, {"t1", "t2", "t3", "t4"});
  }
}

TEST_F(AdminStatsTest, SortedHistograms) {
  store_->histogramFromString("h4", Stats::Histogram::Unit::Unspecified);
  store_->histogramFromString("h3", Stats::Histogram::Unit::Unspecified);
  store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);
  store_->histogramFromString("h2", Stats::Histogram::Unit::Unspecified);
  for (absl::string_view url : {"/stats", "/stats?format=json"}) {
    const CodeResponse code_response = handlerStats(url);
    ASSERT_EQ(Http::Code::OK, code_response.first);
    checkOrder(code_response.second, {"h1", "h2", "h3", "h4"});
  }
}

TEST_F(AdminStatsTest, HandlerStatsInvertFilterText) {
  testInvertFilter("/stats?format=text", "cluster.foo.total", "cluster.bar.total");
}

TEST_F(AdminStatsTest, HandlerStatsInvertFilterPrometheus) {
  testInvertFilter("/stats?format=prometheus", "envoy_cluster_foo_total",
                   "envoy_cluster_bar_total");
}

TEST_F(AdminStatsTest, HandlerStatsInvertFilterJson) {
  testInvertFilter("/stats?format=json", "cluster.foo.total", "cluster.bar.total");
}

// Sets up a test using real threads to reproduce a race between deleting scopes
// and iterating over them.
class ThreadedTest : public testing::Test {
protected:
  // These values were picked by trial and error, with a log added to
  // ThreadLocalStoreImpl::iterateScopesLockHeld for when locked==nullptr. The
  // goal with these numbers was to maximize the number of times we'd have to
  // skip over a deleted scope that fails the lock, while keeping the test
  // duration under a few seconds. On one dev box, these settings allow for
  // about 20 reproductions of the race in a 5 second test.
  static constexpr uint32_t NumThreads = 12;
  static constexpr uint32_t NumScopes = 5;
  static constexpr uint32_t NumStatsPerScope = 5;
  static constexpr uint32_t NumIters = 20;

  ThreadedTest()
      : real_threads_(NumThreads), pool_(symbol_table_), alloc_(symbol_table_),
        store_(std::make_unique<Stats::ThreadLocalStoreImpl>(alloc_)) {
    for (uint32_t i = 0; i < NumStatsPerScope; ++i) {
      counter_names_[i] = pool_.add(absl::StrCat("c", "_", i));
    }
    for (uint32_t i = 0; i < NumScopes; ++i) {
      scope_names_[i] = pool_.add(absl::StrCat("scope", "_", i));
    }
    real_threads_.runOnMainBlocking([this]() {
      store_->initializeThreading(real_threads_.mainDispatcher(), real_threads_.tls());
    });
  }

  ~ThreadedTest() override {
    real_threads_.runOnMainBlocking([this]() {
      ThreadLocal::Instance& tls = real_threads_.tls();
      if (!tls.isShutdown()) {
        tls.shutdownGlobalThreading();
      }
      store_->shutdownThreading();
      tls.shutdownThread();
    });
    real_threads_.exitThreads([this]() {
      scopes_.clear();
      store_.reset();
    });
  }

  // Builds, or re-builds, NumScopes scopes, each of which has NumStatsPerScopes
  // counters. The scopes are kept in an already-sized vector. We keep a
  // fine-grained mutex for each scope just for each entry in the scope vector
  // so we can have multiple threads concurrently rebuilding the scopes.
  void addStats() {
    ASSERT_EQ(NumScopes, scopes_.size());
    for (uint32_t s = 0; s < NumScopes; ++s) {
      Stats::ScopeSharedPtr scope = store_->rootScope()->scopeFromStatName(scope_names_[s]);
      {
        absl::MutexLock lock(scope_mutexes_[s]);
        scopes_[s] = scope;
      }
      for (Stats::StatName counter_name : counter_names_) {
        scope->counterFromStatName(counter_name);
      }
    }
  }

  void statsEndpoint() {
    StatsRequest request(*store_, StatsParams(), cm_);
    Http::TestResponseHeaderMapImpl response_headers;
    request.start(response_headers);
    Buffer::OwnedImpl data;
    while (request.nextChunk(data)) {
    }
    for (const Buffer::RawSlice& slice : data.getRawSlices()) {
      absl::string_view str(static_cast<const char*>(slice.mem_), slice.len_);
      // Sanity check that the /stats endpoint is doing something by counting
      // newlines.
      total_lines_ += std::count_if(str.begin(), str.end(), [](char c) { return c == '\n'; });
    }
  }

  Thread::RealThreadsTestHelper real_threads_;
  Stats::SymbolTableImpl symbol_table_;
  Stats::StatNamePool pool_;
  Stats::Allocator alloc_;
  std::unique_ptr<Stats::ThreadLocalStoreImpl> store_;
  NiceMock<Upstream::MockClusterManager> cm_;
  std::vector<Stats::ScopeSharedPtr> scopes_{NumScopes};
  absl::Mutex scope_mutexes_[NumScopes];
  std::atomic<uint64_t> total_lines_{0};
  Stats::StatName counter_names_[NumStatsPerScope];
  Stats::StatName scope_names_[NumScopes];
};

TEST_F(ThreadedTest, Threaded) {
  real_threads_.runOnAllWorkersBlocking([this]() {
    for (uint32_t i = 0; i < NumIters; ++i) {
      addStats();
      statsEndpoint();
    }
  });

  // We expect all the constants, multiplied together, give us the expected
  // number of lines. However, whenever there is an attempt to iterate over
  // scopes in one thread while another thread has replaced that scope, we will
  // drop some scopes and/or stats in an in-construction scope. So we just test
  // here that the number of lines is between 0.5x and 1.x expected. If this
  // proves flaky we can loosen this check.
  uint32_t expected = NumThreads * NumScopes * NumStatsPerScope * NumIters;
  EXPECT_GE(expected, total_lines_);
  EXPECT_LE(expected / 2, total_lines_);
}

TEST_F(AdminStatsFilterTest, StatsInvalidRegex) {
  for (absl::string_view path :
       {"/stats?filter=*.test", "/stats?format=prometheus&filter=*.test"}) {
    CodeResponse code_response;
    code_response = handlerStats(path);
    EXPECT_EQ("Invalid re2 regex: no argument for repetition operator: *", code_response.second)
        << path;
    EXPECT_EQ(Http::Code::BadRequest, code_response.first) << path;
  }
}

INSTANTIATE_TEST_SUITE_P(IpVersions, AdminInstanceTest,
                         ValuesIn(TestEnvironment::getIpVersionsForTest()));

TEST_P(AdminInstanceTest, TracingStatsDisabled) {
  const std::string& name = admin_.tracingStats().service_forced_.name();
  for (const Stats::CounterSharedPtr& counter : Stats::TestUtil::counters(server_.stats())) {
    EXPECT_NE(counter->name(), name) << "Unexpected tracing stat found in server stats: " << name;
  }
}

TEST_P(AdminInstanceTest, GetRequestJson) {
  Http::TestResponseHeaderMapImpl response_headers;
  std::string body;
  EXPECT_EQ(Http::Code::OK, admin_.request("/stats?format=json", "GET", response_headers, body));
  EXPECT_THAT(body, HasSubstr("{\"stats\":["));
  EXPECT_THAT(std::string(response_headers.getContentTypeValue()), HasSubstr("application/json"));
}

TEST_P(AdminInstanceTest, RecentLookups) {
  Http::TestResponseHeaderMapImpl response_headers;
  std::string body;

  // Recent lookup tracking is disabled by default.
  EXPECT_EQ(Http::Code::OK, admin_.request("/stats/recentlookups", "GET", response_headers, body));
  EXPECT_THAT(body, HasSubstr("Lookup tracking is not enabled"));
  EXPECT_THAT(std::string(response_headers.getContentTypeValue()), HasSubstr("text/plain"));

  EXPECT_EQ(Http::Code::OK,
            admin_.request("/stats/recentlookups/enable", "POST", response_headers, body));
  Stats::StatNamePool pool(server_.stats().symbolTable());
  pool.add("alpha");
  pool.add("beta");
  pool.add("gamma");
  pool.add("alpha");
  pool.add("beta");
  pool.add("alpha");
  EXPECT_EQ(Http::Code::OK, admin_.request("/stats/recentlookups", "GET", response_headers, body));
  EXPECT_THAT(body, HasSubstr("       1 gamma\n       2 beta\n       3 alpha\n"));
}

class StatsHandlerPrometheusTest : public StatsHandlerTest {
public:
  void createTestStats() {
    Stats::StatNameTagVector c1Tags{{makeStat("cluster"), makeStat("c1")}};
    Stats::StatNameTagVector c2Tags{{makeStat("cluster"), makeStat("c2")}};

    Stats::Counter& c1 = store_->rootScope()->counterFromTaggedName(
        makeStat("cluster.upstream.cx.total"), Stats::StatNameTagSpan(c1Tags), {});
    c1.add(10);
    Stats::Counter& c2 = store_->rootScope()->counterFromTaggedName(
        makeStat("cluster.upstream.cx.total"), Stats::StatNameTagSpan(c2Tags), {});
    c2.add(20);

    Stats::Gauge& g1 = store_->rootScope()->gaugeFromTaggedName(
        makeStat("cluster.upstream.cx.active"), Stats::StatNameTagSpan(c1Tags), {},
        Stats::Gauge::ImportMode::Accumulate);
    g1.set(11);
    Stats::Gauge& g2 = store_->rootScope()->gaugeFromTaggedName(
        makeStat("cluster.upstream.cx.active"), Stats::StatNameTagSpan(c2Tags), {},
        Stats::Gauge::ImportMode::Accumulate);
    g2.set(12);

    Stats::TextReadout& t1 = store_->rootScope()->textReadoutFromTaggedName(
        makeStat("control_plane.identifier"), Stats::StatNameTagSpan(c1Tags), {});
    t1.set("cp-1");
  }

  // Unsorted output can come in any order, so compare the sorted lines.
  static std::vector<std::string> sortedLines(absl::string_view output) {
    std::vector<std::string> lines = absl::StrSplit(output, '\n');
    std::sort(lines.begin(), lines.end());
    return lines;
  }
};

class StatsHandlerPrometheusDefaultTest : public StatsHandlerPrometheusTest, public testing::Test {
public:
};

TEST_F(StatsHandlerPrometheusDefaultTest, StatsHandlerPrometheusDefaultTest) {
  const std::string url = "/stats?format=prometheus";

  createTestStats();

  const std::string expected_response = R"EOF(# TYPE envoy_cluster_upstream_cx_total counter
envoy_cluster_upstream_cx_total{cluster="c1"} 10
envoy_cluster_upstream_cx_total{cluster="c2"} 20
# TYPE envoy_cluster_upstream_cx_active gauge
envoy_cluster_upstream_cx_active{cluster="c1"} 11
envoy_cluster_upstream_cx_active{cluster="c2"} 12
)EOF";

  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ(sortedLines(expected_response), sortedLines(code_response.second));
}

TEST_F(StatsHandlerPrometheusDefaultTest, StatsHandlerPrometheusWithFixedTags) {
  store_->setTagProducer(
      Stats::TagProducerImpl::createTagProducer(envoy::config::metrics::v3::StatsConfig(),
                                                {{"cluster", "fixed"}, {"zone", "a"}})
          .value());
  createTestStats();

  // The metric's own cluster tag wins over the fixed tag with the same name.
  const std::string expected_response = R"EOF(# TYPE envoy_cluster_upstream_cx_total counter
envoy_cluster_upstream_cx_total{zone="a",cluster="c1"} 10
envoy_cluster_upstream_cx_total{zone="a",cluster="c2"} 20
# TYPE envoy_cluster_upstream_cx_active gauge
envoy_cluster_upstream_cx_active{zone="a",cluster="c1"} 11
envoy_cluster_upstream_cx_active{zone="a",cluster="c2"} 12
)EOF";

  const CodeResponse code_response = handlerStats("/stats?format=prometheus");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ(sortedLines(expected_response), sortedLines(code_response.second));
}

TEST_F(StatsHandlerPrometheusDefaultTest, StatsHandlerPrometheusInvalidRegex) {
  const std::string url = "/stats?format=prometheus&filter=(+invalid)";

  createTestStats();

  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_THAT(code_response.second, HasSubstr("Invalid re2 regex"));
}

TEST_F(StatsHandlerPrometheusDefaultTest, HandlerStatsPrometheusDefaultHistogramEmission) {
  const std::string url = "/stats?format=prometheus";

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 300, _));
  h1.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  const std::string expected_response = R"EOF(# TYPE envoy_h1 histogram
envoy_h1_bucket{le="0.5"} 0
envoy_h1_bucket{le="1"} 0
envoy_h1_bucket{le="5"} 0
envoy_h1_bucket{le="10"} 0
envoy_h1_bucket{le="25"} 0
envoy_h1_bucket{le="50"} 0
envoy_h1_bucket{le="100"} 0
envoy_h1_bucket{le="250"} 0
envoy_h1_bucket{le="500"} 1
envoy_h1_bucket{le="1000"} 1
envoy_h1_bucket{le="2500"} 1
envoy_h1_bucket{le="5000"} 1
envoy_h1_bucket{le="10000"} 1
envoy_h1_bucket{le="30000"} 1
envoy_h1_bucket{le="60000"} 1
envoy_h1_bucket{le="300000"} 1
envoy_h1_bucket{le="600000"} 1
envoy_h1_bucket{le="1800000"} 1
envoy_h1_bucket{le="3600000"} 1
envoy_h1_bucket{le="+Inf"} 1
envoy_h1_sum{} 304.91803278688524869721732102334
envoy_h1_count{} 1
)EOF";

  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ(expected_response, code_response.second);
}

TEST_F(StatsHandlerPrometheusDefaultTest, HandlerStatsPrometheusExplicitHistogramEmission) {
  const std::string url = "/stats?format=prometheus&histogram_buckets=cumulative";

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 300, _));
  h1.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  const std::string expected_response = R"EOF(# TYPE envoy_h1 histogram
envoy_h1_bucket{le="0.5"} 0
envoy_h1_bucket{le="1"} 0
envoy_h1_bucket{le="5"} 0
envoy_h1_bucket{le="10"} 0
envoy_h1_bucket{le="25"} 0
envoy_h1_bucket{le="50"} 0
envoy_h1_bucket{le="100"} 0
envoy_h1_bucket{le="250"} 0
envoy_h1_bucket{le="500"} 1
envoy_h1_bucket{le="1000"} 1
envoy_h1_bucket{le="2500"} 1
envoy_h1_bucket{le="5000"} 1
envoy_h1_bucket{le="10000"} 1
envoy_h1_bucket{le="30000"} 1
envoy_h1_bucket{le="60000"} 1
envoy_h1_bucket{le="300000"} 1
envoy_h1_bucket{le="600000"} 1
envoy_h1_bucket{le="1800000"} 1
envoy_h1_bucket{le="3600000"} 1
envoy_h1_bucket{le="+Inf"} 1
envoy_h1_sum{} 304.91803278688524869721732102334
envoy_h1_count{} 1
)EOF";

  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ(expected_response, code_response.second);
}

TEST_F(StatsHandlerPrometheusDefaultTest, HandlerStatsPrometheusSummaryEmission) {
  const std::string url = "/stats?format=prometheus&histogram_buckets=summary";

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 300, _));
  h1.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  const std::string expected_response = R"EOF(# TYPE envoy_h1 summary
envoy_h1{quantile="0"} 305
envoy_h1{quantile="0.25"} 305
envoy_h1{quantile="0.5"} 305
envoy_h1{quantile="0.75"} 305
envoy_h1{quantile="0.9"} 305
envoy_h1{quantile="0.95"} 305
envoy_h1{quantile="0.99"} 305
envoy_h1{quantile="0.995"} 305
envoy_h1{quantile="0.999"} 305
envoy_h1{quantile="1"} 305
envoy_h1_sum{} 304.91803278688524869721732102334
envoy_h1_count{} 1
)EOF";

  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ(expected_response, code_response.second);
}

TEST_F(StatsHandlerPrometheusDefaultTest, HandlerStatsPrometheusUnsupportedBucketMode) {
  const std::string url = "/stats?format=prometheus&histogram_buckets=disjoint";

  Stats::Histogram& h1 = store_->histogramFromString("h1", Stats::Histogram::Unit::Unspecified);

  EXPECT_CALL(sink_, onHistogramComplete(Ref(h1), 300, _));
  h1.recordValue(300);

  store_->mergeHistograms([]() -> void {});

  const std::string expected_response = "unsupported prometheus histogram bucket mode";
  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_EQ(expected_response, code_response.second);
}

class StatsHandlerPrometheusWithTextReadoutsTest
    : public StatsHandlerPrometheusTest,
      public testing::TestWithParam<std::tuple<Network::Address::IpVersion, std::string>> {};

INSTANTIATE_TEST_SUITE_P(IpVersionsAndUrls, StatsHandlerPrometheusWithTextReadoutsTest,
                         Combine(ValuesIn(TestEnvironment::getIpVersionsForTest()),
                                 Values("/stats?format=prometheus&text_readouts",
                                        "/stats?format=prometheus&text_readouts=true",
                                        "/stats?format=prometheus&text_readouts=false",
                                        "/stats?format=prometheus&text_readouts=abc")));

TEST_P(StatsHandlerPrometheusWithTextReadoutsTest, StatsHandlerPrometheusWithTextReadoutsTest) {
  const std::string url = std::get<1>(GetParam());

  createTestStats();

  const std::string expected_response = R"EOF(# TYPE envoy_cluster_upstream_cx_total counter
envoy_cluster_upstream_cx_total{cluster="c1"} 10
envoy_cluster_upstream_cx_total{cluster="c2"} 20
# TYPE envoy_cluster_upstream_cx_active gauge
envoy_cluster_upstream_cx_active{cluster="c1"} 11
envoy_cluster_upstream_cx_active{cluster="c2"} 12
# TYPE envoy_control_plane_identifier gauge
envoy_control_plane_identifier{cluster="c1",text_value="cp-1"} 0
)EOF";

  const CodeResponse code_response = handlerStats(url);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ(sortedLines(expected_response), sortedLines(code_response.second));
}

TEST_F(StatsHandlerPrometheusDefaultTest, StatsHandlerPrometheusSortedWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.prometheus_stats_unsorted", "false"}});
  createTestStats();

  // Exact match: families and series are sorted by name.
  const std::string expected_response = R"EOF(# TYPE envoy_cluster_upstream_cx_total counter
envoy_cluster_upstream_cx_total{cluster="c1"} 10
envoy_cluster_upstream_cx_total{cluster="c2"} 20
# TYPE envoy_cluster_upstream_cx_active gauge
envoy_cluster_upstream_cx_active{cluster="c1"} 11
envoy_cluster_upstream_cx_active{cluster="c2"} 12
# TYPE envoy_control_plane_identifier gauge
envoy_control_plane_identifier{cluster="c1",text_value="cp-1"} 0
)EOF";

  const CodeResponse code_response = handlerStats("/stats?format=prometheus&text_readouts");
  EXPECT_EQ(Http::Code::OK, code_response.first);
  EXPECT_EQ(expected_response, code_response.second);
}

TEST_F(StatsHandlerPrometheusDefaultTest, PrometheusEndpoint) {
  createTestStats();
  const CodeResponse code_response = handlerStats("/stats/prometheus?text_readouts", true);
  EXPECT_EQ(Http::Code::OK, code_response.first);
  const std::string expected_response = R"EOF(# TYPE envoy_cluster_upstream_cx_total counter
envoy_cluster_upstream_cx_total{cluster="c1"} 10
envoy_cluster_upstream_cx_total{cluster="c2"} 20
# TYPE envoy_cluster_upstream_cx_active gauge
envoy_cluster_upstream_cx_active{cluster="c1"} 11
envoy_cluster_upstream_cx_active{cluster="c2"} 12
# TYPE envoy_control_plane_identifier gauge
envoy_control_plane_identifier{cluster="c1",text_value="cp-1"} 0
)EOF";
  // The output is not sorted by default.
  EXPECT_EQ(sortedLines(expected_response), sortedLines(code_response.second));
}

TEST_F(StatsHandlerPrometheusDefaultTest, PrometheusEndpointInvalidRegex) {
  const CodeResponse code_response = handlerStats("/stats/prometheus?filter=(+invalid)", true);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_THAT(code_response.second, HasSubstr("Invalid re2 regex"));
}

TEST_F(StatsHandlerPrometheusDefaultTest, PrometheusEndpointUnsupportedBucketMode) {
  const CodeResponse code_response =
      handlerStats("/stats/prometheus?histogram_buckets=disjoint", true);
  EXPECT_EQ(Http::Code::BadRequest, code_response.first);
  EXPECT_EQ("unsupported prometheus histogram bucket mode", code_response.second);
}

TEST_F(StatsHandlerPrometheusDefaultTest, FamiliesFromManyScopesAreNotSplitAcrossChunks) {
  // Default tag extractors turn cluster.<name>.<stat> into cluster.<stat>.
  store_->setTagProducer(Stats::TagProducerImpl::createTagProducer({}, {}).value());

  // Interleave the scopes so that rendering scope by scope would split each family.
  Stats::ScopeSharedPtr c2 = store_->createScope("cluster.c2");
  c2->counterFromString("upstream_rq_total").add(21);
  c2->counterFromString("upstream_cx_total").add(20);
  c2->gaugeFromString("upstream_cx_active", Stats::Gauge::ImportMode::Accumulate).set(22);
  Stats::ScopeSharedPtr empty = store_->createScope("");
  empty->counterFromString("cluster.c3.upstream_cx_total").add(30);
  empty->gaugeFromString("cluster.c3.upstream_cx_active", Stats::Gauge::ImportMode::Accumulate)
      .set(32);
  Stats::ScopeSharedPtr c1 = store_->createScope("cluster.c1");
  c1->counterFromString("upstream_cx_total").add(10);
  c1->counterFromString("upstream_rq_total").add(11);
  Stats::ScopeSharedPtr c4 = store_->createScope("cluster")->createScope("c4");
  c4->counterFromString("upstream_cx_total").add(40);
  store_->rootScope()->counterFromString("cluster.c5.upstream_cx_total").add(50);

  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers;
  const StatsParams params;
  std::unique_ptr<PrometheusStatsFormatter::OutputFormat> output_format =
      PrometheusStatsFormatter::makeOutputFormat(params, request_headers, response_headers);
  const Stats::StoreSnapshot snapshot(*store_, /*include_text_readouts=*/false);
  PrometheusStatsFormatter::ChunkedRenderer renderer(
      snapshot.counters(), snapshot.gauges(), snapshot.histograms(), snapshot.textReadouts(),
      endpoints_helper_.cm_, params, custom_namespaces_, *output_format, {});

  std::vector<std::string> chunks;
  bool more_data;
  do {
    Buffer::OwnedImpl chunk;
    more_data = renderer.nextChunk(chunk, 1);
    chunks.push_back(chunk.toString());
  } while (more_data);

  // One chunk per family, each holding every scope's series.
  ASSERT_EQ(3, chunks.size());
  EXPECT_EQ(R"EOF(# TYPE envoy_cluster_upstream_cx_total counter
envoy_cluster_upstream_cx_total{envoy_cluster_name="c1"} 10
envoy_cluster_upstream_cx_total{envoy_cluster_name="c2"} 20
envoy_cluster_upstream_cx_total{envoy_cluster_name="c3"} 30
envoy_cluster_upstream_cx_total{envoy_cluster_name="c4"} 40
envoy_cluster_upstream_cx_total{envoy_cluster_name="c5"} 50
)EOF",
            chunks[0]);
  EXPECT_EQ(R"EOF(# TYPE envoy_cluster_upstream_rq_total counter
envoy_cluster_upstream_rq_total{envoy_cluster_name="c1"} 11
envoy_cluster_upstream_rq_total{envoy_cluster_name="c2"} 21
)EOF",
            chunks[1]);
  EXPECT_EQ(R"EOF(# TYPE envoy_cluster_upstream_cx_active gauge
envoy_cluster_upstream_cx_active{envoy_cluster_name="c2"} 22
envoy_cluster_upstream_cx_active{envoy_cluster_name="c3"} 32
)EOF",
            chunks[2]);
  EXPECT_EQ(3, renderer.metricNameCount());
}

TEST_F(StatsHandlerPrometheusDefaultTest, ScopeFreedBetweenChunks) {
  // Default tag extractors turn cluster.<name>.<stat> into cluster.<stat>.
  store_->setTagProducer(Stats::TagProducerImpl::createTagProducer({}, {}).value());

  store_->rootScope()->counterFromString("cluster.c1.bind_errors").add(1);
  store_->rootScope()->counterFromString("cluster.c1.upstream_cx_total").add(10);
  // These stats are only referenced by this scope.
  Stats::ScopeSharedPtr scope = store_->createScope("cluster.c2");
  Stats::Counter& counter = scope->counterFromString("upstream_cx_total");
  counter.add(20);
  Stats::Gauge& gauge =
      scope->gaugeFromString("upstream_cx_active", Stats::Gauge::ImportMode::Accumulate);
  gauge.set(22);
  Stats::TextReadout& text_readout = scope->textReadoutFromString("version");
  text_readout.set("v2");
  Stats::Histogram& histogram =
      scope->histogramFromString("upstream_rq_time", Stats::Histogram::Unit::Unspecified);
  EXPECT_CALL(sink_, onHistogramComplete(Ref(histogram), 300, _));
  histogram.recordValue(300);
  store_->mergeHistograms([]() -> void {});

  // Snapshot the stats like PrometheusRequest::start() does.
  Http::TestRequestHeaderMapImpl request_headers;
  Http::TestResponseHeaderMapImpl response_headers;
  const StatsParams params;
  std::unique_ptr<PrometheusStatsFormatter::OutputFormat> output_format =
      PrometheusStatsFormatter::makeOutputFormat(params, request_headers, response_headers);
  const Stats::StoreSnapshot snapshot(*store_, /*include_text_readouts=*/true);
  PrometheusStatsFormatter::ChunkedRenderer renderer(
      snapshot.counters(), snapshot.gauges(), snapshot.histograms(), snapshot.textReadouts(),
      endpoints_helper_.cm_, params, custom_namespaces_, *output_format, {});

  // The first family only holds a root scope stat.
  Buffer::OwnedImpl first_chunk;
  ASSERT_TRUE(renderer.nextChunk(first_chunk, 1));
  EXPECT_EQ(R"EOF(# TYPE envoy_cluster_bind_errors counter
envoy_cluster_bind_errors{envoy_cluster_name="c1"} 1
)EOF",
            first_chunk.toString());

  scope.reset();
  // The snapshots now hold the only references.
  EXPECT_EQ(1, counter.use_count());
  EXPECT_EQ(1, gauge.use_count());
  EXPECT_EQ(1, text_readout.use_count());
  EXPECT_EQ(1, histogram.use_count());

  std::vector<std::string> chunks;
  bool more_data;
  do {
    Buffer::OwnedImpl chunk;
    more_data = renderer.nextChunk(chunk, 1);
    chunks.push_back(chunk.toString());
  } while (more_data);

  ASSERT_EQ(4, chunks.size());
  EXPECT_EQ(R"EOF(# TYPE envoy_cluster_upstream_cx_total counter
envoy_cluster_upstream_cx_total{envoy_cluster_name="c1"} 10
envoy_cluster_upstream_cx_total{envoy_cluster_name="c2"} 20
)EOF",
            chunks[0]);
  EXPECT_EQ(R"EOF(# TYPE envoy_cluster_upstream_cx_active gauge
envoy_cluster_upstream_cx_active{envoy_cluster_name="c2"} 22
)EOF",
            chunks[1]);
  EXPECT_EQ(R"EOF(# TYPE envoy_cluster_version gauge
envoy_cluster_version{envoy_cluster_name="c2",text_value="v2"} 0
)EOF",
            chunks[2]);
  EXPECT_THAT(chunks[3], testing::StartsWith("# TYPE envoy_cluster_upstream_rq_time histogram\n"));
  EXPECT_THAT(chunks[3],
              HasSubstr("envoy_cluster_upstream_rq_time_bucket{envoy_cluster_name=\"c2\","
                        "le=\"500\"} 1\n"));
  EXPECT_THAT(chunks[3],
              HasSubstr("envoy_cluster_upstream_rq_time_count{envoy_cluster_name=\"c2\"} 1\n"));
  EXPECT_EQ(5, renderer.metricNameCount());
}

TEST_F(StatsHandlerPrometheusDefaultTest, PrometheusRequestReleasesSnapshotOnCompletion) {
  Stats::ScopeSharedPtr scope = store_->createScope("cluster.c1");
  Stats::Counter& counter = scope->counterFromString("upstream_cx_total");
  counter.add(10);
  const uint32_t scope_refs = counter.use_count();

  NiceMock<MockInstance> instance;
  EXPECT_CALL(admin_stream_, getRequestHeaders()).WillRepeatedly(ReturnRef(request_headers_));
  EXPECT_CALL(instance, statsConfig()).WillRepeatedly(ReturnRef(stats_config_));
  EXPECT_CALL(stats_config_, flushOnAdmin()).WillRepeatedly(Return(false));
  ON_CALL(instance, stats()).WillByDefault(ReturnRef(*store_));
  ON_CALL(instance, clusterManager()).WillByDefault(ReturnRef(endpoints_helper_.cm_));
  EXPECT_CALL(instance, api()).WillRepeatedly(ReturnRef(api_));
  EXPECT_CALL(api_, customStatNamespaces()).WillRepeatedly(ReturnRef(custom_namespaces_));

  StatsHandler handler(instance);
  request_headers_.setPath("/stats/prometheus");
  Admin::RequestPtr request = handler.makePrometheusRequest(admin_stream_);
  Http::TestResponseHeaderMapImpl response_headers;
  ASSERT_EQ(Http::Code::OK, request->start(response_headers));
  EXPECT_EQ(scope_refs + 1, counter.use_count());

  Buffer::OwnedImpl data;
  while (request->nextChunk(data)) {
  }
  // Once the final chunk completes, the snapshot is released before `request` is destroyed.
  EXPECT_EQ(scope_refs, counter.use_count());
}

} // namespace Server
} // namespace Envoy
