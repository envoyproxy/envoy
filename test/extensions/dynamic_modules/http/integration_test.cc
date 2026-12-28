#include <atomic>

#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/filters/http/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/registry/registry.h"
#include "envoy/server/tracer_config.h"
#include "envoy/tracing/trace_driver.h"

#include "source/common/common/base64.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/logger.h"
#include "source/common/protobuf/protobuf.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/integration/base_overload_integration_test.h"
#include "test/integration/http_integration.h"
#include "test/test_common/logging.h"

#include "absl/synchronization/notification.h"

namespace Envoy {

namespace {

// Counts child spans named "off_thread_work" that were finished, so SpanAcrossCallbacks can confirm
// a span spawned in on_request_headers was finished from a later event hook.
std::atomic<uint32_t>& offThreadWorkSpansFinished() {
  static std::atomic<uint32_t> counter{0};
  return counter;
}

// A minimal tracer that keeps the active span non-null so a module can spawn and finish real child
// spans. Only the child operation name matters here, so every other method is a no-op.
class TestTracerSpan : public Tracing::Span {
public:
  explicit TestTracerSpan(std::string operation) : operation_(std::move(operation)) {}
  void setOperation(absl::string_view operation) override { operation_ = std::string(operation); }
  void setTag(absl::string_view, absl::string_view) override {}
  void log(SystemTime, const std::string&) override {}
  void finishSpan() override {
    if (operation_ == "off_thread_work") {
      offThreadWorkSpansFinished().fetch_add(1);
    }
  }
  void injectContext(Tracing::TraceContext&, const Tracing::UpstreamContext&) override {}
  Tracing::SpanPtr spawnChild(const Tracing::Config&, const std::string& name,
                              SystemTime) override {
    return std::make_unique<TestTracerSpan>(name);
  }
  void setSampled(bool) override {}
  bool exportedSpan() const override { return false; }
  bool useLocalDecision() const override { return false; }
  std::string getBaggage(absl::string_view) override { return ""; }
  void setBaggage(absl::string_view, absl::string_view) override {}
  std::string getTraceId() const override { return ""; }
  std::string getSpanId() const override { return ""; }

private:
  std::string operation_;
};

class TestTracerDriver : public Tracing::Driver {
public:
  Tracing::SpanPtr startSpan(const Tracing::Config&, Tracing::TraceContext&,
                             const StreamInfo::StreamInfo&, const std::string& operation_name,
                             Tracing::Decision) override {
    return std::make_unique<TestTracerSpan>(operation_name);
  }
};

class TestTracerFactory : public Server::Configuration::TracerFactory {
public:
  Tracing::DriverSharedPtr
  createTracerDriver(const Protobuf::Message&,
                     Server::Configuration::TracerFactoryContext&) override {
    return std::make_shared<TestTracerDriver>();
  }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  std::string name() const override { return "envoy.tracers.dynamic_modules_test"; }
};

REGISTER_FACTORY(TestTracerFactory, Server::Configuration::TracerFactory);

} // namespace

class DynamicModulesIntegrationTest : public testing::TestWithParam<std::string>,
                                      public HttpIntegrationTest {
public:
  // To reduce tests, we use v4 for Rust tests and v6 for C++ and Golang tests.
  DynamicModulesIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam() == "Rust"
                                                        ? Envoy::Network::Address::IpVersion::v4
                                                        : Envoy::Network::Address::IpVersion::v6) {
    setUpstreamProtocol(Http::CodecType::HTTP2);
  };

  // Makes the test module of the language under test loadable, and returns its name.
  std::string setUpIntegrationTestModule() {
    std::string module_name = "http_integration_test";
    if (GetParam() != "rust_static") {
      TestEnvironment::setEnvVar(
          "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
          TestEnvironment::substitute(
              "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/" + GetParam()),
          1);
    } else {
      module_name += "_static";
    }
    TestEnvironment::setEnvVar("GODEBUG", "cgocheck=0", 1);
    return module_name;
  }

  void
  initializeFilter(const std::string& filter_name, const std::string& config = "",
                   const std::string& per_route_config = "",
                   const std::string& type_url = "type.googleapis.com/google.protobuf.StringValue",
                   bool upstream_filter = false, const std::string& per_route_type_url = "") {
    const std::string module_name = setUpIntegrationTestModule();

    constexpr auto filter_config = R"EOF(
name: envoy.extensions.filters.http.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
  dynamic_module_config:
    name: {}
  filter_name: {}
  filter_config:
    "@type": {}
    value: {}
)EOF";

    if (!per_route_config.empty()) {
      // The per-route config defaults to using ``type_url`` so existing callers continue to share
      // the same Any type for both the filter and per-route configuration.
      const std::string& effective_per_route_type_url =
          per_route_type_url.empty() ? type_url : per_route_type_url;
      constexpr auto filter_per_route_config = R"EOF(
dynamic_module_config:
  name: {}
filter_name: {}
filter_config:
  "@type": {}
  value: {}
)EOF";
      envoy::extensions::filters::http::dynamic_modules::v3::DynamicModuleFilterPerRoute
          per_route_config_proto;
      TestUtility::loadFromYaml(fmt::format(filter_per_route_config, module_name, filter_name,
                                            effective_per_route_type_url, per_route_config),
                                per_route_config_proto);

      config_helper_.addConfigModifier(
          [per_route_config_proto](envoy::extensions::filters::network::http_connection_manager::
                                       v3::HttpConnectionManager& cfg) {
            auto* config = cfg.mutable_route_config()
                               ->mutable_virtual_hosts()
                               ->Mutable(0)
                               ->mutable_typed_per_filter_config();

            std::ignore = (*config)["envoy.extensions.filters.http.dynamic_modules"].PackFrom(
                per_route_config_proto);
          });
    }

    config_helper_.addConfigModifier(setEnableDownstreamTrailersHttp1());
    config_helper_.addConfigModifier(setEnableUpstreamTrailersHttp1());
    if (add_cluster_1_) {
      // After the modifiers above, which expect cluster_0 alone, so that cluster_1 copies it.
      config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
        cluster->MergeFrom(bootstrap.static_resources().clusters(0));
        cluster->set_name("cluster_1");
      });
    }
    config_helper_.prependFilter(
        fmt::format(filter_config, module_name, filter_name, type_url, config), !upstream_filter);
    initialize();
  }

  void expectCppRequestHookExceptionSendsA500(const std::string& hook);
  void expectCppHookExceptionResetsTheStream(const std::string& hook);
  void expectNoCppHookAfterThrow(uint64_t after_throw);
  IntegrationStreamDecoderPtr sendRequestAboveTheWatermark(const std::string& hook);

  // Whether initializeFilter adds cluster_1, a copy of cluster_0 on a second upstream.
  bool add_cluster_1_ = false;

  // Runs a Go filter whose Create stores shared data and then fails or succeeds as filter_name
  // says, behind a reader filter that reports on the response what that Create left under its key.
  // A local reply runs every encoder filter, so the reader sees the 500 of a failed Create too.
  void runGoCreateSharedDataTest(const std::string& filter_name, absl::string_view status,
                                 absl::string_view key, absl::string_view data) {
#ifdef __APPLE__
    if (GetParam() == "go") {
      GTEST_SKIP() << "Go module deadlocks server teardown on macOS, see #46905";
    }
#endif
    if (GetParam() != "go") {
      GTEST_SKIP() << "the shared data filters are only in the go test module";
    }
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
          route->clear_route();
          route->mutable_direct_response()->set_status(200);
        });
    config_helper_.prependFilter(fmt::format(R"EOF(
name: envoy.extensions.filters.http.dynamic_modules.create_data
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
  dynamic_module_config:
    name: http_integration_test
  filter_name: {}
)EOF",
                                             filter_name));
    initializeFilter("failed_create_data_reader");

    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
    auto response = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "host"}});
    ASSERT_TRUE(response->waitForEndStream());

    EXPECT_TRUE(response->complete());
    EXPECT_EQ(status, response->headers().Status()->value().getStringView());
    const auto key_header = response->headers().get(Http::LowerCaseString("create-data-key"));
    ASSERT_EQ(1U, key_header.size());
    EXPECT_EQ(key, key_header[0]->value().getStringView());
    const auto data_header = response->headers().get(Http::LowerCaseString("create-data"));
    ASSERT_EQ(1U, data_header.size());
    EXPECT_EQ(data, data_header[0]->value().getStringView());
  }

  void runHeaderCallbacksTest(bool upstream_filter) {
    initializeFilter("header_callbacks", "dog:cat", "",
                     "type.googleapis.com/google.protobuf.StringValue", upstream_filter);
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

    Http::TestRequestHeaderMapImpl request_headers{{"foo", "bar"},
                                                   {":method", "POST"},
                                                   {":path", "/test/long/url"},
                                                   {":scheme", "http"},
                                                   {":authority", "host"}};
    Http::TestRequestTrailerMapImpl request_trailers{{"foo", "bar"}};
    Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"foo", "bar"}};
    Http::TestResponseTrailerMapImpl response_trailers{{"foo", "bar"}};

    auto encoder_decoder = codec_client_->startRequest(request_headers);
    auto response = std::move(encoder_decoder.second);
    codec_client_->sendData(encoder_decoder.first, 10, false);
    codec_client_->sendTrailers(encoder_decoder.first, request_trailers);

    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(response_headers, false);
    upstream_request_->encodeData(10, false);
    upstream_request_->encodeTrailers(response_trailers);

    ASSERT_TRUE(response->waitForEndStream());

    // Verify the proxied request was received upstream, as expected.
    EXPECT_TRUE(upstream_request_->complete());
    EXPECT_EQ(10U, upstream_request_->bodyLength());
    // Verify that the headers/trailers are added as expected.
    EXPECT_EQ(
        "cat",
        upstream_request_->headers().get(Http::LowerCaseString("dog"))[0]->value().getStringView());
    EXPECT_EQ("cat", upstream_request_->trailers()
                         .get()
                         ->get(Http::LowerCaseString("dog"))[0]
                         ->value()
                         .getStringView());
    // Verify the proxied response was received downstream, as expected.
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().Status()->value().getStringView());
    EXPECT_EQ(10U, response->body().size());
    // Verify that the headers/trailers are added as expected.
    EXPECT_EQ("cat",
              response->headers().get(Http::LowerCaseString("dog"))[0]->value().getStringView());
    EXPECT_EQ(
        "cat",
        response->trailers().get()->get(Http::LowerCaseString("dog"))[0]->value().getStringView());
  }
};

#ifndef __SANITIZE_ADDRESS__
// TODO(wbpcode): address sanitizer cannot handle the cross shared libraries vptr casts.
// and we need to figure out a way to fix it.
auto DynamicModulesIntegrationTestValues = testing::Values("rust", "rust_static", "go", "cpp");
#else
auto DynamicModulesIntegrationTestValues = testing::Values("rust", "rust_static", "go");
#endif

INSTANTIATE_TEST_SUITE_P(
    IpVersions, DynamicModulesIntegrationTest, DynamicModulesIntegrationTestValues,
    Extensions::DynamicModules::DynamicModuleTestLanguages::languageParamToTestName);

TEST_P(DynamicModulesIntegrationTest, PassThrough) {
  initializeFilter("passthrough");

  // Create a client aimed at Envoy’s default HTTP port.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  // Create some request headers.
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};

  // Send the request headers from the client, wait until they are received upstream. When they
  // are received, send the default response headers from upstream and wait until they are
  // received at by client
  auto response = sendRequestAndWaitForResponse(request_headers, 10, default_response_headers_, 10);

  // Verify the proxied request was received upstream, as expected.
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(10U, upstream_request_->bodyLength());
  // Verify the proxied response was received downstream, as expected.
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ(10U, response->body().size());
}

TEST_P(DynamicModulesIntegrationTest, FilterConstructorFailsClosed) {
  // A module whose filter constructor fails must return a 500 to the client instead of crashing the
  // worker. Only the Rust module can force this path with a caught constructor panic.
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    GTEST_SKIP() << "the filter_new_panic filter is only in the rust test module";
  }
  initializeFilter("filter_new_panic");

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response;
  // The caught constructor panic is what leaves a null filter, so pin the 500 to that path.
  EXPECT_LOG_CONTAINS("error", "caught panic at FFI boundary", {
    response = codec_client_->makeHeaderOnlyRequest(request_headers);
    ASSERT_TRUE(response->waitForEndStream());
  });

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().Status()->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, GoHttpFilterConstructorPanicFailsClosed) {
  // A Go module whose filter constructor panics must fail closed with a 500 instead of aborting the
  // worker. The Go SDK panic barrier recovers the panic at the ABI boundary and returns a null
  // filter.
#ifdef __APPLE__
  if (GetParam() == "go") {
    GTEST_SKIP() << "Go module deadlocks server teardown on macOS, see #46905";
  }
#endif
  if (GetParam() != "go") {
    GTEST_SKIP() << "this exercises the Go SDK panic barrier";
  }
  initializeFilter("filter_new_panic");

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response;
  EXPECT_LOG_CONTAINS("error", "recovered panic at the ABI boundary", {
    response = codec_client_->makeHeaderOnlyRequest(request_headers);
    ASSERT_TRUE(response->waitForEndStream());
  });

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().Status()->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, GoHttpFilterFactoryReturningNilFailsClosed) {
  // A Go filter factory whose Create returns nil must fail the request with a 500, as a nil Go
  // network filter closes its connection, instead of letting the request through unfiltered.
#ifdef __APPLE__
  if (GetParam() == "go") {
    GTEST_SKIP() << "Go module deadlocks server teardown on macOS, see #46905";
  }
#endif
  if (GetParam() != "go") {
    GTEST_SKIP() << "the filter_new_nil filter is only in the go test module";
  }
  initializeFilter("filter_new_nil");

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response;
  // The SDK's warning is what ties the 500 to the nil filter rather than to another failure.
  EXPECT_LOG_CONTAINS("warn", "http filter factory returned no filter", {
    response = codec_client_->makeHeaderOnlyRequest(request_headers);
    ASSERT_TRUE(response->waitForEndStream());
  });

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().Status()->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, GoHttpFilterCreateSharedDataReachesTheStream) {
  // The control for the two cases below: data a successful Create stores stays under its key.
  runGoCreateSharedDataTest("filter_new_set_data", "200", "set", "present");
}

TEST_P(DynamicModulesIntegrationTest, GoHttpFilterFactoryReturningNilReleasesItsSharedData) {
  // A Create that stores shared data and returns nil must release the data and blank its key,
  // since a key left in the stream's metadata would name the address of released data.
  runGoCreateSharedDataTest("filter_new_nil_set_data", "500", "blank", "absent");
}

TEST_P(DynamicModulesIntegrationTest, GoHttpFilterConstructorPanicReleasesItsSharedData) {
  // A Create that stores shared data and then panics must release and blank it the same way.
  runGoCreateSharedDataTest("filter_new_panic_set_data", "500", "blank", "absent");
}

TEST_P(DynamicModulesIntegrationTest, HttpFilterConstructorExceptionFailsClosed) {
  // A C++ module whose filter constructor throws must fail closed with a 500 instead of aborting
  // the worker. The C++ SDK barrier catches the exception at the ABI boundary and returns a null
  // filter.
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_on_filter_new filter is only in the cpp test module";
  }
  initializeFilter("throw_on_filter_new");

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response;
  EXPECT_LOG_CONTAINS("error", "caught exception at the ABI boundary", {
    response = codec_client_->makeHeaderOnlyRequest(request_headers);
    ASSERT_TRUE(response->waitForEndStream());
  });

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().Status()->value().getStringView());
}

// A C++ filter that throws from a request hook gets a 500, which carries the response code details
// dynamic_module_filter_exception.
void DynamicModulesIntegrationTest::expectCppRequestHookExceptionSendsA500(
    const std::string& hook) {
  initializeFilter("throw_in_hook", hook);
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  const Http::TestRequestHeaderMapImpl request_headers{
      {":method", "POST"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  IntegrationStreamDecoderPtr response;
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"error", "caught exception at the ABI boundary"},
                                  {"debug", "dynamic_module_filter_exception"}}),
      {
        if (hook == "request_trailers") {
          auto encoder_decoder = codec_client_->startRequest(request_headers);
          response = std::move(encoder_decoder.second);
          codec_client_->sendData(encoder_decoder.first, 10, false);
          codec_client_->sendTrailers(encoder_decoder.first,
                                      Http::TestRequestTrailerMapImpl{{"trailer", "value"}});
        } else {
          // The body goes out with the headers, since the 500 and the reset that answer a throw in
          // the request headers hook can free the request encoder before a later sendData().
          response = codec_client_->makeRequestWithBody(request_headers, 10);
        }
        ASSERT_TRUE(response->waitForEndStream());
      });

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().Status()->value().getStringView());
  EXPECT_EQ("Internal Server Error: filter exception", response->body());
  expectNoCppHookAfterThrow(0);
}

// A C++ filter that throws from a response hook or an asynchronous hook resets the stream, since a
// response may already be on its way downstream.
void DynamicModulesIntegrationTest::expectCppHookExceptionResetsTheStream(const std::string& hook) {
  initializeFilter("throw_in_hook", hook);
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  IntegrationStreamDecoderPtr response;
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages({{"error", "caught exception at the ABI boundary"}}), {
        response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
        if (hook != "scheduled") {
          // The callout or the request reaches the upstream, which answers it.
          waitForNextUpstreamRequest();
          upstream_request_->encodeHeaders(default_response_headers_, false);
          if (hook == "response_trailers") {
            upstream_request_->encodeData(10, false);
            upstream_request_->encodeTrailers(
                Http::TestResponseTrailerMapImpl{{"trailer", "value"}});
          } else {
            upstream_request_->encodeData(10, true);
          }
        }
        ASSERT_TRUE(response->waitForReset());
      });
  EXPECT_FALSE(response->complete());
  expectNoCppHookAfterThrow(0);
}

// Waits until Envoy destroyed the filter, which is after every hook of the stream ran, and checks
// how many hooks ran after the filter threw.
void DynamicModulesIntegrationTest::expectNoCppHookAfterThrow(uint64_t after_throw) {
  test_server_->waitForCounter("dynamicmodulescustom.throw_in_hook_destroyed_total",
                               testing::Eq(1));
  EXPECT_EQ(after_throw,
            test_server_->counter("dynamicmodulescustom.throw_in_hook_after_throw_total")->value());
}

// The SDK stops the request headers when the hook throws, so a later hook cannot continue
// them and they never reach the upstream.
TEST_P(DynamicModulesIntegrationTest, CppHttpFilterRequestHeadersExceptionSendsA500) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppRequestHookExceptionSendsA500("request_headers");
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_rq_total")->value());
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterRequestBodyExceptionSendsA500) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppRequestHookExceptionSendsA500("request_body");
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterRequestTrailersExceptionSendsA500) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppRequestHookExceptionSendsA500("request_trailers");
}

// A request hook that throws after the filter sent its own local reply keeps that reply, and the
// filter is not called again.
TEST_P(DynamicModulesIntegrationTest, CppHttpFilterExceptionAfterLocalReplyKeepsTheReply) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  initializeFilter("throw_in_hook", "request_headers_after_local_reply");
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("403", response->headers().Status()->value().getStringView());
  EXPECT_EQ("denied", response->body());
  expectNoCppHookAfterThrow(0);
}

// A throw in the local reply hook is only logged, and the filter keeps running: the request headers
// hook that sent the reply goes on, and the stream complete hook still runs.
TEST_P(DynamicModulesIntegrationTest, CppHttpFilterLocalReplyExceptionKeepsTheFilterRunning) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  initializeFilter("throw_in_hook", "local_reply");
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("403", response->headers().Status()->value().getStringView());
  expectNoCppHookAfterThrow(2);
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterResponseHeadersExceptionResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppHookExceptionResetsTheStream("response_headers");
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterResponseBodyExceptionResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppHookExceptionResetsTheStream("response_body");
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterResponseTrailersExceptionResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppHookExceptionResetsTheStream("response_trailers");
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterScheduledExceptionResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppHookExceptionResetsTheStream("scheduled");
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterCalloutDoneExceptionResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppHookExceptionResetsTheStream("http_callout_done");
}

// A callout stream hook that throws while the filter handles the local reply of another filter
// cannot reset the stream from there, so the local reply hook resets it, rather than leaving the
// failed filter to hold that reply. Here the route's direct response is that reply, and the filter
// resets its callout stream from the local reply hook, whose reset hook throws.
TEST_P(DynamicModulesIntegrationTest,
       CppHttpFilterExceptionInsideAnotherLocalReplyResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        route->clear_route();
        auto* direct_response = route->mutable_direct_response();
        direct_response->set_status(200);
        direct_response->mutable_body()->set_inline_string("ok");
      });
  initializeFilter("throw_in_hook", "http_stream_reset_in_local_reply");
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForReset());

  EXPECT_FALSE(response->complete());
  expectNoCppHookAfterThrow(0);
}

// A callout stream hook that throws inside the local reply hook of the filter's own reply leaves
// that reply to go out. The request headers hook that sent it goes on after the throw, which the
// counter sees once.
TEST_P(DynamicModulesIntegrationTest, CppHttpFilterExceptionInsideItsOwnLocalReplyKeepsTheReply) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  initializeFilter("throw_in_hook", "http_stream_reset_in_own_local_reply");
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("403", response->headers().Status()->value().getStringView());
  EXPECT_EQ("denied", response->body());
  expectNoCppHookAfterThrow(1);
}

// The same, when the module's local reply hook also asks for a reset, which the SDK keeps.
TEST_P(DynamicModulesIntegrationTest,
       CppHttpFilterExceptionInsideItsOwnLocalReplyKeepsTheModuleReset) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  initializeFilter("throw_in_hook", "http_stream_reset_in_own_local_reply_and_reset");
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForReset());

  EXPECT_FALSE(response->complete());
  expectNoCppHookAfterThrow(1);
}

// A callout stream hook that throws while the request headers hook resets that stream resets the
// downstream stream.
TEST_P(DynamicModulesIntegrationTest, CppHttpFilterNestedExceptionInRequestHeadersResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  initializeFilter("throw_in_hook", "http_stream_reset_in_request_headers");
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForReset());

  EXPECT_FALSE(response->complete());
  expectNoCppHookAfterThrow(0);
}

TEST_P(DynamicModulesIntegrationTest, CppHttpFilterCalloutStreamHeadersExceptionResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  expectCppHookExceptionResetsTheStream("http_stream_headers");
}

// Sets a small buffer limit and adds cluster_1 on a second upstream for the callout streams, then
// sends a request whose large response from cluster_0 takes the downstream connection above its
// high watermark.
IntegrationStreamDecoderPtr
DynamicModulesIntegrationTest::sendRequestAboveTheWatermark(const std::string& hook) {
  setUpstreamCount(2);
  add_cluster_1_ = true;
  config_helper_.setBufferLimits(1024, 1024);
  initializeFilter("throw_in_hook", hook);
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest(0);
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData(64 * 1024, true);
  return response;
}

// A throw in the high watermark hook is only logged, and the response completes.
TEST_P(DynamicModulesIntegrationTest, CppHttpFilterWatermarkExceptionKeepsTheFilterRunning) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  auto response = sendRequestAboveTheWatermark("downstream_watermark");
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ(64 * 1024, response->body().size());
  test_server_->waitForCounter("dynamicmodulescustom.throw_in_hook_destroyed_total",
                               testing::Eq(1));
  EXPECT_LT(0,
            test_server_->counter("dynamicmodulescustom.throw_in_hook_after_throw_total")->value());
}

// A callout stream hook that throws inside the high watermark hook cannot end the stream there, so
// the SDK resets it from a scheduled event.
TEST_P(DynamicModulesIntegrationTest, CppHttpFilterExceptionInsideAWatermarkHookResetsTheStream) {
  if (GetParam() != "cpp") {
    GTEST_SKIP() << "the throw_in_hook filter is only in the cpp test module";
  }
  auto response = sendRequestAboveTheWatermark("http_stream_reset_in_watermark");
  ASSERT_TRUE(response->waitForReset());

  EXPECT_FALSE(response->complete());
  expectNoCppHookAfterThrow(0);
}

TEST_P(DynamicModulesIntegrationTest, GenericSecretCallbacks) {
  // The module subscribes by name with no config source, so the name resolves against the
  // statically configured secrets.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* secret = bootstrap.mutable_static_resources()->add_secrets();
    secret->set_name("test_secret");
    secret->mutable_generic_secret()->mutable_secret()->set_inline_string("super_secret_value");
  });

  initializeFilter("generic_secret_callbacks", "test_secret");

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  // The value the module read while handling the request.
  EXPECT_EQ(
      "super_secret_value",
      response->headers().get(Http::LowerCaseString("x-secret-value"))[0]->value().getStringView());
  // The value the module read from the config context while the configuration was being loaded.
  EXPECT_EQ("super_secret_value", response->headers()
                                      .get(Http::LowerCaseString("x-secret-value-at-config"))[0]
                                      ->value()
                                      .getStringView());
}

TEST_P(DynamicModulesIntegrationTest, UpstreamConnectionId) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    GTEST_SKIP() << "the upstream_connection_id filter is only in the rust test module";
  }

  initializeFilter("upstream_connection_id");

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};

  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, LogLevel) {
  if (GetParam() == "cpp") {
    GTEST_SKIP() << "the log_level filter is only in the rust and go test modules";
  }

  // Pin the dynamic modules logger to a known level so the assertions are deterministic, and
  // restore it afterwards to avoid affecting other tests.
  auto& logger = Logger::Registry::getLog(Logger::Id::dynamic_modules);
  const spdlog::level::level_enum original_level = logger.level();
  logger.set_level(spdlog::level::warn);

  initializeFilter("log_level");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  logger.set_level(original_level);

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  // Warn is index 3 in the ABI log level enum.
  EXPECT_EQ(
      "3",
      response->headers().get(Http::LowerCaseString("x-log-level"))[0]->value().getStringView());
  // Info is below the configured level so it is disabled, Error is above it so it is enabled.
  EXPECT_EQ("false", response->headers()
                         .get(Http::LowerCaseString("x-log-info-enabled"))[0]
                         ->value()
                         .getStringView());
  EXPECT_EQ("true", response->headers()
                        .get(Http::LowerCaseString("x-log-error-enabled"))[0]
                        ->value()
                        .getStringView());
}

// The log callback reports the module source location of the log statement rather than a location
// inside Envoy. This exercises each SDK's call-site capture end to end.
TEST_P(DynamicModulesIntegrationTest, LogReportsModuleSourceLocation) {
#ifdef __APPLE__
  if (GetParam() == "go") {
    GTEST_SKIP() << "Go module deadlocks server teardown on macOS, see #46905";
  }
#endif
  const std::string expected_source_file = GetParam() == "go"    ? "http_integration_test.go"
                                           : GetParam() == "cpp" ? "http_integration_test.cc"
                                                                 : "http_integration_test.rs";

  initializeFilter("passthrough");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};

  Envoy::LogLevelSetter save_levels(spdlog::level::info);
  Envoy::StartStopRecording recording(Envoy::GetLogSink());
  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->complete());

  // The passthrough filter logs from on_request_headers. That line must carry the module source
  // location instead of a location inside Envoy.
  bool found = false;
  for (const std::string& message : recording.messages()) {
    if (message.find("on_request_headers called") == std::string::npos) {
      continue;
    }
    found = true;
    EXPECT_NE(std::string::npos, message.find(expected_source_file)) << message;
    EXPECT_EQ(std::string::npos, message.find("abi_impl.cc")) << message;
  }
  EXPECT_TRUE(found);
}

// A `direct_response` route is served as a local reply. The module did not send it, so its
// response callbacks must still run. Regression test for the C++ SDK, which set the same
// `local_reply_sent_` flag on the local-reply notification that it sets when the module itself
// calls `sendLocalResponse()`, and then skipped every response callback for the stream.
TEST_P(DynamicModulesIntegrationTest, ResponseCallbacksOnLocalReply) {
#ifdef __APPLE__
  if (GetParam() == "go") {
    // Not this test: with a Go module loaded, ~IntegrationTestServer never returns, because the
    // exiting server thread runs macOS pthread key destructors and one of them enters the Go
    // runtime and does not come back. The request itself succeeds. See #46905. Scoped to Apple
    // platforms because Go is the only SDK here whose runtime installs key destructors and this
    // has not been seen on Linux.
    GTEST_SKIP() << "Go module deadlocks server teardown on macOS, see #46905";
  }
#endif
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        route->clear_route();
        auto* direct_response = route->mutable_direct_response();
        direct_response->set_status(200);
        direct_response->mutable_body()->set_inline_string("ok");
      });
  initializeFilter("local_reply_response_headers");
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));

  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/test/long/url"},
                                     {":scheme", "http"},
                                     {":authority", "host"}});
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("called", response->headers()
                          .get(Http::LowerCaseString("on-response-headers"))[0]
                          ->value()
                          .getStringView());
}

TEST_P(DynamicModulesIntegrationTest, HeaderCallbacks) { runHeaderCallbacksTest(false); }

TEST_P(DynamicModulesIntegrationTest, HeaderCallbacksWithUpstreamFilter) {
  runHeaderCallbacksTest(true);
}

TEST_P(DynamicModulesIntegrationTest, StructConfig) {
  if (GetParam() != "go") {
    // The struct config test is only for Golang filter because it's easy to verify.
    return;
  }

  initializeFilter("http_struct_config", R"({"dog":"cat"})", "",
                   "type.googleapis.com/google.protobuf.Struct");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{{"foo", "bar"},
                                                 {":method", "POST"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "host"}};
  Http::TestRequestTrailerMapImpl request_trailers{{"foo", "bar"}};
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"foo", "bar"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"foo", "bar"}};

  auto encoder_decoder = codec_client_->startRequest(request_headers);
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(encoder_decoder.first, 10, false);
  codec_client_->sendTrailers(encoder_decoder.first, request_trailers);

  waitForNextUpstreamRequest();
  // Verify that the headers/trailers are added as expected.
  EXPECT_EQ(
      "cat",
      upstream_request_->headers().get(Http::LowerCaseString("dog"))[0]->value().getStringView());

  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(10, false);
  upstream_request_->encodeTrailers(response_trailers);

  ASSERT_TRUE(response->waitForEndStream());

  // Verify the proxied request was received upstream, as expected.
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(10U, upstream_request_->bodyLength());
}

TEST_P(DynamicModulesIntegrationTest, BytesConfig) {
  initializeFilter("header_callbacks", "ZG9nOmNhdA==" /* echo -n "dog:cat" | base64 */, "",
                   "type.googleapis.com/google.protobuf.BytesValue");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{{"foo", "bar"},
                                                 {":method", "POST"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "host"}};
  Http::TestRequestTrailerMapImpl request_trailers{{"foo", "bar"}};
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"foo", "bar"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"foo", "bar"}};

  auto encoder_decoder = codec_client_->startRequest(request_headers);
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(encoder_decoder.first, 10, false);
  codec_client_->sendTrailers(encoder_decoder.first, request_trailers);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(10, false);
  upstream_request_->encodeTrailers(response_trailers);

  ASSERT_TRUE(response->waitForEndStream());

  // Verify the proxied request was received upstream, as expected.
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(10U, upstream_request_->bodyLength());
  // Verify that the headers/trailers are added as expected.
  EXPECT_EQ(
      "cat",
      upstream_request_->headers().get(Http::LowerCaseString("dog"))[0]->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, HeaderCallbacksOnCreation) {
  initializeFilter("header_callbacks_on_creation", "dog:cat", "",
                   "type.googleapis.com/google.protobuf.StringValue");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{{"foo", "bar"},
                                                 {":method", "POST"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "host"}};
  Http::TestRequestTrailerMapImpl request_trailers{{"foo", "bar"}};
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"foo", "bar"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"foo", "bar"}};

  auto encoder_decoder = codec_client_->startRequest(request_headers);
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(encoder_decoder.first, 10, false);
  codec_client_->sendTrailers(encoder_decoder.first, request_trailers);

  waitForNextUpstreamRequest();
  // Verify that the headers are added as expected in the filter.
  EXPECT_EQ(
      "cat",
      upstream_request_->headers().get(Http::LowerCaseString("dog"))[0]->value().getStringView());
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(10, false);
  upstream_request_->encodeTrailers(response_trailers);

  ASSERT_TRUE(response->waitForEndStream());

  // Verify the proxied request was received upstream, as expected.
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(10U, upstream_request_->bodyLength());
}

TEST_P(DynamicModulesIntegrationTest, PerRouteConfig) {
  initializeFilter("per_route_config", "a", "b");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{{"foo", "bar"},
                                                 {":method", "POST"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "host"}};

  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  EXPECT_TRUE(upstream_request_->complete());
  // Verify that the headers/trailers are added as expected.
  EXPECT_EQ("a", upstream_request_->headers()
                     .get(Http::LowerCaseString("x-config"))[0]
                     ->value()
                     .getStringView());
  EXPECT_EQ("b", upstream_request_->headers()
                     .get(Http::LowerCaseString("x-per-route-config"))[0]
                     ->value()
                     .getStringView());
}

// Verifies that a ``google.protobuf.Struct`` per-route configuration is serialized to a JSON
// string before being passed to the dynamic module.
TEST_P(DynamicModulesIntegrationTest, PerRouteStructConfig) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    // The per_route_config test filter that surfaces the raw config bytes back as a header is
    // implemented by the Rust integration test data, so the Struct check is scoped to those
    // language flavors.
    return;
  }

  // The regular filter config remains a ``StringValue``, preserving the existing semantics of
  // the per_route_config test filter for the ``x-config`` header, while the per-route override
  // is supplied as a ``google.protobuf.Struct``.
  initializeFilter("per_route_config", "a", R"({"struct_key":"struct_value"})",
                   "type.googleapis.com/google.protobuf.StringValue", false,
                   "type.googleapis.com/google.protobuf.Struct");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{{"foo", "bar"},
                                                 {":method", "POST"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "host"}};

  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("a", upstream_request_->headers()
                     .get(Http::LowerCaseString("x-config"))[0]
                     ->value()
                     .getStringView());
  // The per-route ``Struct`` must arrive as its JSON serialization rather than as raw protobuf
  // binary bytes (which would have started with a ``0x0a`` wire-tag byte and broken any module
  // that attempted to ``json.Unmarshal`` the payload). See
  // https://github.com/envoyproxy/envoy/issues/44733.
  EXPECT_EQ(R"({"struct_key":"struct_value"})",
            upstream_request_->headers()
                .get(Http::LowerCaseString("x-per-route-config"))[0]
                ->value()
                .getStringView());
}

// Verifies that the ``value`` of an ``xds.type.v3.TypedStruct`` per-route configuration is
// serialized to JSON before being passed to the module, the same payload a plain
// ``google.protobuf.Struct`` produces while preserving a logical type URL for config dumps.
TEST_P(DynamicModulesIntegrationTest, PerRouteTypedStructConfig) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    // The per_route_config test filter that surfaces the raw config bytes back as a header is
    // implemented by the Rust integration test data, so the TypedStruct check is scoped to those
    // language flavors.
    return;
  }

  // The regular filter config remains a ``StringValue`` for the ``x-config`` header, while the
  // per-route override is supplied as an ``xds.type.v3.TypedStruct`` whose ``value`` carries the
  // Struct payload.
  initializeFilter("per_route_config", "a", R"({"struct_key":"struct_value"})",
                   "type.googleapis.com/google.protobuf.StringValue", false,
                   "type.googleapis.com/xds.type.v3.TypedStruct");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{{"foo", "bar"},
                                                 {":method", "POST"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "host"}};

  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("a", upstream_request_->headers()
                     .get(Http::LowerCaseString("x-config"))[0]
                     ->value()
                     .getStringView());
  // The per-route ``TypedStruct`` must arrive as the JSON serialization of its ``value`` field,
  // identical to the payload a plain ``Struct`` produces.
  EXPECT_EQ(R"({"struct_key":"struct_value"})",
            upstream_request_->headers()
                .get(Http::LowerCaseString("x-per-route-config"))[0]
                ->value()
                .getStringView());
}

TEST_P(DynamicModulesIntegrationTest, BodyCallbacks) {
  initializeFilter("body_callbacks");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{{":method", "POST"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "test.com"}};
  auto encoder_decoder = codec_client_->startRequest(request_headers, false);
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(encoder_decoder.first, "request", false);
  codec_client_->sendData(encoder_decoder.first, "_b", false);
  codec_client_->sendData(encoder_decoder.first, "ody", true);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData("res", false);
  upstream_request_->encodeData("ponse", false);
  upstream_request_->encodeData("_body", true);

  ASSERT_TRUE(response->waitForEndStream());

  // Verify the proxied request was received upstream, as expected.
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("new_request_body", upstream_request_->body().toString());
  // Verify the proxied response was received downstream, as expected.
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("new_response_body", response->body());
}

TEST_P(DynamicModulesIntegrationTest, BodyCallbacks_WithoutBuffering) {
  initializeFilter("body_callbacks", "immediate_end_of_stream");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto response = codec_client_->makeRequestWithBody(default_request_headers_, "request_body");

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData("response_body", true);

  ASSERT_TRUE(response->waitForEndStream());

  // Verify the proxied request was received upstream, as expected.
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ("new_request_body", upstream_request_->body().toString());
  // Verify the proxied response was received downstream, as expected.
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("new_response_body", response->body());
}

TEST_P(DynamicModulesIntegrationTest, SendResponseFromOnRequestHeaders) {
  initializeFilter("send_response", "on_request_headers");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  auto body = response->body();
  EXPECT_EQ("local_response_body_from_on_request_headers", body);
  EXPECT_EQ(
      "some_value",
      response->headers().get(Http::LowerCaseString("some_header"))[0]->value().getStringView());
}

// A live, non-serializable object stored in filter state at Request lifespan is carried across
// recreate_stream: the rebuilt filter recovers the same object and echoes its value.
TEST_P(DynamicModulesIntegrationTest, FilterStateObjectSurvivesRecreateStream) {
  if (GetParam() != "rust" && GetParam() != "rust_static" && GetParam() != "go") {
    GTEST_SKIP()
        << "the filter_state_object_recreate filter is only in the rust and go test modules";
  }
  initializeFilter("filter_state_object_recreate");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("0xabcd", response->headers()
                          .get(Http::LowerCaseString("x-live-object-value"))[0]
                          ->value()
                          .getStringView());
}

// recreate_stream tears the filter chain down on the module's own stack. The in-module filter is
// destroyed from the deferred deletion list, so the hook keeps using itself and calling back into
// Envoy after the teardown. A synchronous destroy would have dropped the filter before its hook
// resumed, so the first request would report a non-zero drop count. Each request builds a filter
// for the original stream and one for the recreated stream, so the second request also pins down
// that the dispatcher really runs the deferred destroy rather than dropping it.
TEST_P(DynamicModulesIntegrationTest, ModuleUsesItselfAfterRecreateStream) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    GTEST_SKIP() << "the use_self_after_teardown filter is only in the rust test module";
  }
  initializeFilter("use_self_after_teardown");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto sendRequestAndExpectRecreated = [this]() {
    IntegrationStreamDecoderPtr response =
        codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().Status()->value().getStringView());
    auto recreated = response->headers().get(Http::LowerCaseString("x-recreated"));
    ASSERT_FALSE(recreated.empty());
    EXPECT_EQ("true", recreated[0]->value().getStringView());
  };

  constexpr absl::string_view log_line =
      "recreated with state alive-torn-down after {} drops, header_set=true recreated=true "
      "append=false drain=false route=false";
  EXPECT_LOG_CONTAINS_ALL_OF(Envoy::ExpectedLogMessages({{"info", fmt::format(log_line, 0)},
                                                         {"info", fmt::format(log_line, 2)}}),
                             {
                               sendRequestAndExpectRecreated();
                               sendRequestAndExpectRecreated();
                             });
}

TEST_P(DynamicModulesIntegrationTest, SendResponseFromOnRequestBody) {
  initializeFilter("send_response", "on_request_body");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  codec_client_->sendData(encoder_decoder.first, 10, true);

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  auto body = response->body();
  EXPECT_EQ("local_response_body_from_on_request_body", body);
  EXPECT_EQ(
      "some_value",
      response->headers().get(Http::LowerCaseString("some_header"))[0]->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, SendResponseFromOnResponseHeaders) {
  initializeFilter("send_response", "on_response_headers");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);
  auto response = std::move(encoder_decoder.second);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, false);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().Status()->value().getStringView());
  auto body = response->body();
  EXPECT_EQ("local_response_body_from_on_response_headers", body);
  EXPECT_EQ(
      "some_value",
      response->headers().get(Http::LowerCaseString("some_header"))[0]->value().getStringView());
}

// Regression test for the streaming-response re-entry fix. The filter produces its response with
// send_response_headers and stamps a marker from on_response_headers. Before the fix the streaming
// response re-entered that hook and leaked the marker onto the module's own response. Rust-only
// because the streaming_response_reentry filter lives in the rust test module.
TEST_P(DynamicModulesIntegrationTest, StreamingResponseDoesNotReenterEncodeHooks) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    GTEST_SKIP() << "the streaming_response_reentry filter is only in the rust test module";
  }
  initializeFilter("streaming_response_reentry");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);
  auto response = std::move(encoder_decoder.second);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_FALSE(response->headers().get(Http::LowerCaseString("x-produced")).empty());
  // The module's response hook must not run for the response it produced.
  EXPECT_TRUE(response->headers().get(Http::LowerCaseString("x-reentered")).empty());
}

// Regression test for CatchUnwind re-entry. The filter is wrapped in the SDK's CatchUnwind panic
// guard and completes its response with end-of-stream from on_scheduled. Completing with eos drives
// FilterManager::onStreamComplete inline, synchronously re-entering the same wrapped filter's
// on_stream_complete while the on_scheduled catch frame is still on the stack. on_stream_complete
// bumps a counter; before the fix the re-entrant call is misread as a poisoned filter and skipped,
// so the counter never moves. Rust-only because the reentrant_stream_complete filter lives in the
// rust test module.
TEST_P(DynamicModulesIntegrationTest, ReentrantStreamCompleteRunsUnderCatchUnwind) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    GTEST_SKIP() << "the reentrant_stream_complete filter is only in the rust test module";
  }
  initializeFilter("reentrant_stream_complete");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);
  auto response = std::move(encoder_decoder.second);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("yes",
            response->headers().get(Http::LowerCaseString("x-done"))[0]->value().getStringView());

  // on_stream_complete must run even though the response was completed (eos) from on_scheduled,
  // which re-enters the CatchUnwind-wrapped filter synchronously.
  test_server_->waitForCounter("dynamicmodulescustom.reentrant_stream_complete_total",
                               testing::Eq(1));
}

TEST_P(DynamicModulesIntegrationTest, StreamTimingIsAvailableOnStreamComplete) {
  initializeFilter("stream_timing");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 10, default_response_headers_, 10);

  EXPECT_TRUE(response->complete());
  test_server_->waitForCounter("dynamicmodulescustom.stream_timing_observed_total", testing::Eq(1));
}

TEST_P(DynamicModulesIntegrationTest, HttpCalloutsNonExistentCluster) {
  initializeFilter("http_callouts", "missing");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().Status()->value().getStringView());
  EXPECT_EQ("bar",
            response->headers().get(Http::LowerCaseString("foo"))[0]->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, HttpCalloutsOK) {
  initializeFilter("http_callouts", "cluster_0");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  waitForNextUpstreamRequest();

  Http::TestRequestHeaderMapImpl response_headers{{"some_header", "some_value"},
                                                  {":status", "200"}};
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData("response_body_from_callout", true);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("local_response_body", response->body());
}

TEST_P(DynamicModulesIntegrationTest, Scheduler) {
  initializeFilter("http_filter_scheduler");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);
  auto response = std::move(encoder_decoder.second);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
}

// The add-metadata-encode-headers filter sits between the module and the router, so it adds
// metadata before the module sees the response headers, and the filter manager hands that metadata
// to the module once the module's headers hook returns StopIteration. The metadata must not mark
// the response as continued, or the module's later continue_encoding is dropped and the response
// never completes. The cpp module stops all iteration instead, so the filter manager holds the
// metadata until the module continues, and those cases pass either way.
TEST_P(DynamicModulesIntegrationTest, SchedulerResumesResponseAfterMetadata) {
  config_helper_.prependFilter(R"EOF(
name: add-metadata-encode-headers-filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.AddMetadataEncodeHeadersFilterConfig
)EOF");
  initializeFilter("http_filter_scheduler");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);
  auto response = std::move(encoder_decoder.second);
  // Keep the decoder alive while closing a stalled stream after an assertion failure.
  Cleanup cleanup([this]() { cleanupUpstreamAndDownstream(); });

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
}

// The request direction. The request-metadata filter sits in front of the module and adds metadata
// in its decodeHeaders, and the filter manager hands that metadata to the module once the module's
// headers hook returns StopIteration. The metadata must not mark the request as continued, or the
// module's later continue_decoding is dropped and the request never reaches the upstream. As in
// the response case, the cpp module's stop all keeps the metadata from it until it continues.
TEST_P(DynamicModulesIntegrationTest, SchedulerResumesRequestAfterMetadata) {
  // Config modifiers run when the config is finalized, after initializeFilter() prepends the
  // module, so this puts the metadata filter in front of it.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        TestUtility::loadFromYaml(R"EOF(
name: request-metadata-filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.RequestMetadataFilterConfig
)EOF",
                                  *hcm.add_http_filters());
        for (int i = hcm.http_filters_size() - 1; i > 0; --i) {
          hcm.mutable_http_filters()->SwapElements(i, i - 1);
        }
      });
  initializeFilter("http_filter_scheduler");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  // The headers carry no end of stream. With it the filter manager would add an empty body after
  // the metadata, and a body chunk the module continues resumes the request on its own. So only
  // the module's continue_decoding sends these headers upstream, and a request stalled in the
  // module fails this bounded wait.
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  Cleanup cleanup([this]() { cleanupUpstreamAndDownstream(); });
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());

  codec_client_->sendData(encoder_decoder.first, 0, true);
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
}

// A module stops all iteration at the request headers, and its continue replays the buffered body
// into its body hook, which appends one byte and stops the request again. The module's second
// continue resumes it.
TEST_P(DynamicModulesIntegrationTest, ContinueAfterAReplayedBodyStopsAgain) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    GTEST_SKIP() << "the continue_replay_stops_again filter is only in the rust test module";
  }
  initializeFilter("continue_replay_stops_again");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  // Keep the decoder alive while closing a stalled stream after an assertion failure.
  Cleanup cleanup([this]() { cleanupUpstreamAndDownstream(); });
  codec_client_->sendData(encoder_decoder.first, 10, true);

  // A stalled body fails these waits instead of aborting the test, so the cleanup closes the
  // stream.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ(11U, upstream_request_->bodyLength());
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
}

// A module spawns a child span in on_request_headers, does off-thread work, and finishes the span
// from the scheduled event hook. The request completes and the tracer confirms the span was
// finished, proving a span can outlive the event hook that created it.
TEST_P(DynamicModulesIntegrationTest, SpanAcrossCallbacks) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* tracing = hcm.mutable_tracing();
        // Always trace so the active span is present and the module can spawn a child span.
        tracing->mutable_random_sampling()->set_value(100.0);
        auto* provider = tracing->mutable_provider();
        provider->set_name("envoy.tracers.dynamic_modules_test");
        std::ignore = provider->mutable_typed_config()->PackFrom(Protobuf::Struct());
      });
  const uint32_t before = offThreadWorkSpansFinished().load();
  initializeFilter("span_across_callbacks");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_, true);
  auto response = std::move(encoder_decoder.second);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_GE(offThreadWorkSpansFinished().load(), before + 1);
}

TEST_P(DynamicModulesIntegrationTest, FakeExternalCache) {
  initializeFilter("fake_external_cache");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  // Non existent cache key should return 200 OK with body.
  {
    auto headers = default_request_headers_;
    headers.addCopy(Http::LowerCaseString("cacahe-key"), "non-existent");
    auto encoder_decoder = codec_client_->startRequest(headers, true);
    auto response = std::move(encoder_decoder.second);
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(default_response_headers_, true);
    EXPECT_EQ("req", upstream_request_->headers()
                         .get(Http::LowerCaseString("on-scheduled"))[0]
                         ->value()
                         .getStringView());
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().Status()->value().getStringView());
    EXPECT_EQ(
        "res",
        response->headers().get(Http::LowerCaseString("on-scheduled"))[0]->value().getStringView());
    EXPECT_TRUE(response->body().empty());
  }
  // Existing cache key should return 200 OK with body and shouldn't reach the upstream.
  {
    auto headers = default_request_headers_;
    headers.addCopy(Http::LowerCaseString("cacahe-key"), "existing");
    auto encoder_decoder = codec_client_->startRequest(headers, true);
    auto response = std::move(encoder_decoder.second);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().Status()->value().getStringView());
    EXPECT_EQ("yes",
              response->headers().get(Http::LowerCaseString("cached"))[0]->value().getStringView());
    EXPECT_EQ("cached_response_body", response->body());
  }
}

TEST_P(DynamicModulesIntegrationTest, StatsCallbacks) {
  initializeFilter("stats_callbacks", "header_to_count,header_to_set");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  // All modules emit a counter directly from the config context (no per-stream filter),
  // exercising config-scoped metric emission.
  test_server_->waitForCounter("dynamicmodulescustom.config_total", testing::Ge(1));

  // End-to-end request
  {
    Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
    request_headers.addCopy(Http::LowerCaseString("header_to_count"), "3");
    request_headers.addCopy(Http::LowerCaseString("header_to_set"), "100");
    auto encoder_decoder = codec_client_->startRequest(request_headers, true);
    auto response = std::move(encoder_decoder.second);
    waitForNextUpstreamRequest();
    test_server_->waitUntilHistogramHasSamples("dynamicmodulescustom.requests_header_values");

    EXPECT_EQ(test_server_->counter("dynamicmodulescustom.requests_total")->value(), 1);
    EXPECT_EQ(test_server_->gauge("dynamicmodulescustom.requests_pending")->value(), 1);
    EXPECT_EQ(test_server_->gauge("dynamicmodulescustom.requests_set_value")->value(), 100);
    auto requests_header_values =
        test_server_->histogram("dynamicmodulescustom.requests_header_values");
    EXPECT_EQ(
        TestUtility::readSampleCount(test_server_->server().dispatcher(), *requests_header_values),
        1);
    EXPECT_EQ(static_cast<int>(TestUtility::readSampleSum(test_server_->server().dispatcher(),
                                                          *requests_header_values)),
              3);

    EXPECT_EQ(
        test_server_
            ->counter(
                "dynamicmodulescustom.entrypoint_total.entrypoint.on_request_headers.method.GET")
            ->value(),
        1);
    EXPECT_EQ(
        test_server_
            ->gauge(
                "dynamicmodulescustom.entrypoint_pending.entrypoint.on_request_headers.method.GET")
            ->value(),
        1);
    EXPECT_EQ(test_server_
                  ->gauge("dynamicmodulescustom.entrypoint_set_value.entrypoint.on_request_headers."
                          "method.GET")
                  ->value(),
              100);
    auto request_entrypoint_header_values = test_server_->histogram(
        "dynamicmodulescustom.entrypoint_header_values.entrypoint.on_request_headers.method.GET");
    EXPECT_EQ(TestUtility::readSampleCount(test_server_->server().dispatcher(),
                                           *request_entrypoint_header_values),
              1);
    EXPECT_EQ(static_cast<int>(TestUtility::readSampleSum(test_server_->server().dispatcher(),
                                                          *request_entrypoint_header_values)),
              3);

    Http::TestResponseHeaderMapImpl response_headers = default_response_headers_;
    response_headers.addCopy(Http::LowerCaseString("header_to_count"), "3");
    response_headers.addCopy(Http::LowerCaseString("header_to_set"), "999");
    upstream_request_->encodeHeaders(response_headers, false);
    response->waitForHeaders();
    test_server_->waitUntilHistogramHasSamples(
        "dynamicmodulescustom.entrypoint_header_values.entrypoint.on_response_headers.method.GET");

    EXPECT_EQ("200", response->headers().Status()->value().getStringView());

    EXPECT_EQ(
        test_server_
            ->counter(
                "dynamicmodulescustom.entrypoint_total.entrypoint.on_response_headers.method.GET")
            ->value(),
        1);
    EXPECT_EQ(
        test_server_
            ->gauge(
                "dynamicmodulescustom.entrypoint_pending.entrypoint.on_response_headers.method.GET")
            ->value(),
        1);
    EXPECT_EQ(test_server_
                  ->gauge("dynamicmodulescustom.entrypoint_set_value.entrypoint.on_response_"
                          "headers.method.GET")
                  ->value(),
              999);
    auto response_entrypoint_header_values = test_server_->histogram(
        "dynamicmodulescustom.entrypoint_header_values.entrypoint.on_response_headers.method.GET");
    EXPECT_EQ(TestUtility::readSampleCount(test_server_->server().dispatcher(),
                                           *response_entrypoint_header_values),
              1);
    EXPECT_EQ(static_cast<int>(TestUtility::readSampleSum(test_server_->server().dispatcher(),
                                                          *response_entrypoint_header_values)),
              3);

    Buffer::OwnedImpl response_data("goodbye");
    upstream_request_->encodeData(response_data, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());

    EXPECT_EQ(
        test_server_
            ->gauge(
                "dynamicmodulescustom.entrypoint_pending.entrypoint.on_response_headers.method.GET")
            ->value(),
        0);

    // Check if stats preserved within filter
    EXPECT_EQ(
        test_server_
            ->counter(
                "dynamicmodulescustom.entrypoint_total.entrypoint.on_request_headers.method.GET")
            ->value(),
        1);
    EXPECT_EQ(
        test_server_
            ->gauge(
                "dynamicmodulescustom.entrypoint_pending.entrypoint.on_request_headers.method.GET")
            ->value(),
        0);
    EXPECT_EQ(test_server_
                  ->gauge("dynamicmodulescustom.entrypoint_set_value.entrypoint.on_request_headers."
                          "method.GET")
                  ->value(),
              100);
    EXPECT_EQ(TestUtility::readSampleCount(test_server_->server().dispatcher(),
                                           *request_entrypoint_header_values),
              1);
    EXPECT_EQ(static_cast<int>(TestUtility::readSampleSum(test_server_->server().dispatcher(),
                                                          *request_entrypoint_header_values)),
              3);
    EXPECT_EQ(
        test_server_
            ->counter(
                "dynamicmodulescustom.entrypoint_total.entrypoint.on_response_headers.method.GET")
            ->value(),
        1);
    EXPECT_EQ(test_server_
                  ->gauge("dynamicmodulescustom.entrypoint_set_value.entrypoint.on_response_"
                          "headers.method.GET")
                  ->value(),
              999);
    EXPECT_EQ(TestUtility::readSampleCount(test_server_->server().dispatcher(),
                                           *response_entrypoint_header_values),
              1);
    EXPECT_EQ(static_cast<int>(TestUtility::readSampleSum(test_server_->server().dispatcher(),
                                                          *response_entrypoint_header_values)),
              3);
  }

  // Test stat values persisted after filter is destroyed
  {
    Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
    request_headers.addCopy(Http::LowerCaseString("header_to_count"), "13");
    auto encoder_decoder = codec_client_->startRequest(request_headers, true);
    auto response = std::move(encoder_decoder.second);
    waitForNextUpstreamRequest();
    test_server_->waitForNumHistogramSamplesGe("dynamicmodulescustom.requests_header_values", 2);

    EXPECT_EQ(test_server_->counter("dynamicmodulescustom.requests_total")->value(), 2);
    EXPECT_EQ(test_server_->gauge("dynamicmodulescustom.requests_pending")->value(), 1);
    EXPECT_EQ(test_server_->gauge("dynamicmodulescustom.requests_set_value")->value(),
              100); // set above in first request
    auto requests_header_values =
        test_server_->histogram("dynamicmodulescustom.requests_header_values");
    EXPECT_EQ(
        TestUtility::readSampleCount(test_server_->server().dispatcher(), *requests_header_values),
        2);
    EXPECT_EQ(static_cast<int>(TestUtility::readSampleSum(test_server_->server().dispatcher(),
                                                          *requests_header_values)),
              3 + 13);

    EXPECT_EQ(
        test_server_
            ->counter(
                "dynamicmodulescustom.entrypoint_total.entrypoint.on_request_headers.method.GET")
            ->value(),
        2);
    EXPECT_EQ(
        test_server_
            ->gauge(
                "dynamicmodulescustom.entrypoint_pending.entrypoint.on_request_headers.method.GET")
            ->value(),
        1);
    EXPECT_EQ(test_server_
                  ->gauge("dynamicmodulescustom.entrypoint_set_value.entrypoint.on_request_headers."
                          "method.GET")
                  ->value(),
              100); // set above in first request
    auto request_entrypoint_header_values = test_server_->histogram(
        "dynamicmodulescustom.entrypoint_header_values.entrypoint.on_request_headers.method.GET");
    EXPECT_EQ(TestUtility::readSampleCount(test_server_->server().dispatcher(),
                                           *request_entrypoint_header_values),
              2);
    EXPECT_EQ(static_cast<int>(TestUtility::readSampleSum(test_server_->server().dispatcher(),
                                                          *request_entrypoint_header_values)),
              3 + 13);

    Http::TestResponseHeaderMapImpl response_headers = default_response_headers_;
    response_headers.addCopy(Http::LowerCaseString("header_to_count"), "5");
    response_headers.addCopy(Http::LowerCaseString("header_to_set"), "1000");
    upstream_request_->encodeHeaders(response_headers, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
  }
}

TEST_P(DynamicModulesIntegrationTest, UpstreamConnectionAttemptsAreAvailableOnStreamComplete) {
  initializeFilter("upstream_connection_attempts");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 10, default_response_headers_, 10);

  EXPECT_TRUE(response->complete());
  test_server_->waitForCounter("dynamicmodulescustom.upstream_connection_attempts_observed_total",
                               testing::Eq(1));
}

TEST_P(DynamicModulesIntegrationTest, CustomMetricsNamespace) {
  // Skip for non-Rust languages to avoid duplication.
  if (GetParam() != "rust") {
    GTEST_SKIP() << "Custom namespace test only runs for Rust";
  }

  TestEnvironment::setEnvVar(
      "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
      TestEnvironment::substitute("{{ test_rundir }}/test/extensions/dynamic_modules/test_data/" +
                                  GetParam()),
      1);
  TestEnvironment::setEnvVar("GODEBUG", "cgocheck=0", 1);

  // Configure filter with custom metrics_namespace.
  constexpr auto filter_config_yaml = R"EOF(
name: envoy.extensions.filters.http.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
  dynamic_module_config:
    name: http_integration_test
    metrics_namespace: myapp
  filter_name: stats_callbacks
  filter_config:
    "@type": type.googleapis.com/google.protobuf.StringValue
    value: header_to_count,header_to_set
)EOF";

  config_helper_.addConfigModifier(setEnableDownstreamTrailersHttp1());
  config_helper_.addConfigModifier(setEnableUpstreamTrailersHttp1());
  config_helper_.prependFilter(filter_config_yaml);
  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy(Http::LowerCaseString("header_to_count"), "5");
  request_headers.addCopy(Http::LowerCaseString("header_to_set"), "42");
  auto encoder_decoder = codec_client_->startRequest(request_headers, true);
  auto response = std::move(encoder_decoder.second);
  waitForNextUpstreamRequest();
  test_server_->waitUntilHistogramHasSamples("myapp.requests_header_values");

  // Verify stats are using the custom namespace "myapp" instead of default "dynamicmodulescustom".
  EXPECT_EQ(test_server_->counter("myapp.requests_total")->value(), 1);
  EXPECT_EQ(test_server_->gauge("myapp.requests_pending")->value(), 1);
  EXPECT_EQ(test_server_->gauge("myapp.requests_set_value")->value(), 42);

  Http::TestResponseHeaderMapImpl response_headers = default_response_headers_;
  upstream_request_->encodeHeaders(response_headers, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
}

std::string terminal_filter_config;

class DynamicModulesTerminalIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  DynamicModulesTerminalIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, GetParam(), terminal_filter_config) {};

  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    terminal_filter_config = absl::StrCat(ConfigHelper::baseConfig(), R"EOF(
    filter_chains:
      filters:
        name: envoy.filters.network.http_connection_manager
        typed_config:
          '@type': type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
          http_filters:
          - name: http_integration_test
            typed_config:
              '@type': type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
              dynamic_module_config:
                name: http_integration_test
              filter_name: streaming_terminal_filter
              terminal_filter: true
          route_config:
            virtual_hosts:
            - domains:
              - '*'
              name: local_proxy_route
          stat_prefix: ingress_http
    per_connection_buffer_limit_bytes: 1024
      )EOF");
  }

  void SetUp() override { HttpIntegrationTest::initialize(); }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, DynamicModulesTerminalIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(DynamicModulesTerminalIntegrationTest, StreamingTerminalFilter) {
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  Http::RequestEncoder& request_encoder = encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("terminal",
            response->headers().get(Http::LowerCaseString("x-filter"))[0]->value().getStringView());

  response->waitForBodyData(12);
  EXPECT_EQ("Who are you?", response->body());
  response->clearBody();

  auto large_response_chunk = std::string(1024, 'a');
  codec_client_->sendData(request_encoder, "Envoy", false);
  // Have the client read only a chunk at a time to ensure watermarks are
  // triggered.
  for (int i = 0; i < 8; i++) {
    response->waitForBodyData(1024 * (i + 1));
  }
  auto large_response = std::string("");
  for (int i = 0; i < 8; i++) {
    large_response += large_response_chunk;
  }
  EXPECT_EQ(large_response, response->body());
  response->clearBody();

  codec_client_->sendData(request_encoder, "Nope", true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("Thanks!", response->body());
  EXPECT_EQ("finished", response->trailers()
                            .get()
                            ->get(Http::LowerCaseString("x-status"))[0]
                            ->value()
                            .getStringView());
  unsigned int above_watermark_count;
  unsigned int below_watermark_count;
  EXPECT_TRUE(absl::SimpleAtoi(response->trailers()
                                   .get()
                                   ->get(Http::LowerCaseString("x-above-watermark-count"))[0]
                                   ->value()
                                   .getStringView(),
                               &above_watermark_count));
  EXPECT_TRUE(absl::SimpleAtoi(response->trailers()
                                   .get()
                                   ->get(Http::LowerCaseString("x-below-watermark-count"))[0]
                                   ->value()
                                   .getStringView(),
                               &below_watermark_count));
  // The filter goes over the watermark count on large response body chunk. With 8 writes, we
  // expect the counts to generally be 8. However, the response flow is executed to completion
  // as soon as the 8th chunk is received by the client. In practice, it is extremely likely
  // for the filter to get 8 above watermark callbacks, and highly likely to get the 8 corresponding
  // below watermark callbacks, but it is conceivable timing issues can cause either to be one
  // lower. Checking 7 or 8 should be a good test while also having no chance of flakiness.
  EXPECT_GE(above_watermark_count, 7);
  EXPECT_LE(above_watermark_count, 8);
  EXPECT_GE(below_watermark_count, 7);
  EXPECT_EQ(below_watermark_count, 8);
}

// Test basic HTTP stream callout. A GET request with streaming response.
TEST_P(DynamicModulesIntegrationTest, HttpStreamBasic) {
  initializeFilter("http_stream_basic", "cluster_0");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  waitForNextUpstreamRequest();

  // Send response headers.
  Http::TestRequestHeaderMapImpl response_headers{{":status", "200"}};
  upstream_request_->encodeHeaders(response_headers, false);

  // Send response body.
  upstream_request_->encodeData("response_from_upstream", true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("stream_callout_success", response->body());
  EXPECT_EQ(
      "basic",
      response->headers().get(Http::LowerCaseString("x-stream-test"))[0]->value().getStringView());
}

// Test bidirectional HTTP stream callout. A POST request with streaming request and response.
TEST_P(DynamicModulesIntegrationTest, HttpStreamBidirectional) {
  initializeFilter("http_stream_bidirectional", "cluster_0");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  waitForNextUpstreamRequest();

  // Verify the filter sent request data in chunks.
  EXPECT_TRUE(upstream_request_->complete());
  std::string received_body = upstream_request_->body().toString();
  EXPECT_EQ("chunk1chunk2", received_body);

  // Verify trailers were sent.
  EXPECT_TRUE(upstream_request_->trailers().get() != nullptr);

  // Send response with headers, data, and trailers.
  Http::TestRequestHeaderMapImpl response_headers{{":status", "200"}};
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData("chunk_a", false);
  upstream_request_->encodeData("chunk_b", false);
  Http::TestResponseTrailerMapImpl response_trailers{{"x-response-trailer", "value"}};
  upstream_request_->encodeTrailers(response_trailers);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("bidirectional_success", response->body());
  EXPECT_EQ(
      "bidirectional",
      response->headers().get(Http::LowerCaseString("x-stream-test"))[0]->value().getStringView());
  EXPECT_EQ(
      "2",
      response->headers().get(Http::LowerCaseString("x-chunks-sent"))[0]->value().getStringView());
  // Should have received at least 1 data chunk. Due to buffering, the two chunks sent by the
  // upstream may be coalesced into a single chunk by the time they reach the dynamic module.
  EXPECT_GE(std::stoi(std::string(response->headers()
                                      .get(Http::LowerCaseString("x-chunks-received"))[0]
                                      ->value()
                                      .getStringView())),
            1);
}

// Test upstream reset logic.
TEST_P(DynamicModulesIntegrationTest, HttpStreamUpstreamReset) {
  initializeFilter("upstream_reset", "cluster_0");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  auto response = std::move(encoder_decoder.second);
  waitForNextUpstreamRequest();

  // Send partial response and then reset from upstream to simulate mid-stream failure.
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData("partial", false);
  upstream_request_->encodeResetStream();

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());
  EXPECT_EQ("upstream_reset", response->body());
  EXPECT_EQ("true",
            response->headers().get(Http::LowerCaseString("x-reset"))[0]->value().getStringView());
}

TEST_P(DynamicModulesIntegrationTest, ConfigScheduler) {
  initializeFilter("http_config_scheduler");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  // Poll until the config is updated.
  for (int i = 0; i < 20; ++i) {
    auto response =
        sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
    EXPECT_TRUE(upstream_request_->complete());
    EXPECT_TRUE(response->complete());

    auto status_header = upstream_request_->headers().get(Http::LowerCaseString("x-test-status"));
    // It should be present.
    ASSERT_FALSE(status_header.empty());
    auto status = status_header[0]->value().getStringView();

    if (status == "true") {
      return;
    }
    absl::SleepFor(absl::Milliseconds(100));
  }
  FAIL() << "Config was not updated in time";
}

// A scheduled event emits a metric through the filter config, with no stream involved.
TEST_P(DynamicModulesIntegrationTest, ConfigSchedulerEmitsMetric) {
  if (GetParam() != "rust" && GetParam() != "rust_static") {
    GTEST_SKIP() << "the scheduled event metric is only in the rust test module";
  }
  initializeFilter("http_config_scheduler");
  test_server_->waitForGauge("dynamicmodulescustom.config_scheduled_events", testing::Eq(1));
}

// Test buffer limit callbacks for non-terminal filters.
TEST_P(DynamicModulesIntegrationTest, BufferLimitFilter) {
  initializeFilter("buffer_limit_filter");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());

  // Verify the buffer limit headers were set by the filter.
  auto initial_limit_header =
      response->headers().get(Http::LowerCaseString("x-initial-buffer-limit"));
  ASSERT_FALSE(initial_limit_header.empty());
  uint64_t initial_limit;
  EXPECT_TRUE(absl::SimpleAtoi(initial_limit_header[0]->value().getStringView(), &initial_limit));

  auto current_limit_header =
      response->headers().get(Http::LowerCaseString("x-current-buffer-limit"));
  ASSERT_FALSE(current_limit_header.empty());
  uint64_t current_limit;
  EXPECT_TRUE(absl::SimpleAtoi(current_limit_header[0]->value().getStringView(), &current_limit));

  // The filter should have either kept the existing limit (if already >= 65536) or increased it.
  // The default buffer limit in Envoy is 16MB (16777216), so the filter should have kept it.
  EXPECT_GE(current_limit, 65536);
  // The initial and current limits should be the same if initial was already >= 65536.
  if (initial_limit >= 65536) {
    EXPECT_EQ(current_limit, initial_limit);
  } else {
    EXPECT_EQ(current_limit, 65536);
  }
}

TEST_P(DynamicModulesIntegrationTest, ListMetadataCallbacks) {
  initializeFilter("list_metadata_callbacks");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);

  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());

  // Verify number list (3 elements: 10, 20, 30).
  auto num_size = response->headers().get(Http::LowerCaseString("x-list-num-size"));
  ASSERT_FALSE(num_size.empty());
  EXPECT_EQ("3", num_size[0]->value().getStringView());
  auto num_0 = response->headers().get(Http::LowerCaseString("x-list-num-0"));
  ASSERT_FALSE(num_0.empty());
  EXPECT_EQ("10", num_0[0]->value().getStringView());
  auto num_1 = response->headers().get(Http::LowerCaseString("x-list-num-1"));
  ASSERT_FALSE(num_1.empty());
  EXPECT_EQ("20", num_1[0]->value().getStringView());
  auto num_2 = response->headers().get(Http::LowerCaseString("x-list-num-2"));
  ASSERT_FALSE(num_2.empty());
  EXPECT_EQ("30", num_2[0]->value().getStringView());

  // Verify string list (2 elements: "hello", "world").
  auto str_size = response->headers().get(Http::LowerCaseString("x-list-str-size"));
  ASSERT_FALSE(str_size.empty());
  EXPECT_EQ("2", str_size[0]->value().getStringView());
  auto str_0 = response->headers().get(Http::LowerCaseString("x-list-str-0"));
  ASSERT_FALSE(str_0.empty());
  EXPECT_EQ("hello", str_0[0]->value().getStringView());
  auto str_1 = response->headers().get(Http::LowerCaseString("x-list-str-1"));
  ASSERT_FALSE(str_1.empty());
  EXPECT_EQ("world", str_1[0]->value().getStringView());

  // Verify bool list (2 elements: true, false).
  auto bool_size = response->headers().get(Http::LowerCaseString("x-list-bool-size"));
  ASSERT_FALSE(bool_size.empty());
  EXPECT_EQ("2", bool_size[0]->value().getStringView());
  auto bool_0 = response->headers().get(Http::LowerCaseString("x-list-bool-0"));
  ASSERT_FALSE(bool_0.empty());
  EXPECT_EQ("true", bool_0[0]->value().getStringView());
  auto bool_1 = response->headers().get(Http::LowerCaseString("x-list-bool-1"));
  ASSERT_FALSE(bool_1.empty());
  EXPECT_EQ("false", bool_1[0]->value().getStringView());
}

// Reads every runtime type through the module's SDK and confirms both paths: a key present in the
// static runtime layer yields its configured value, and an absent key yields the default the module
// passed in. The module reads these while its config is being created on the main thread, and the
// Go module also reads them again from its response hook on the worker thread, which must see the
// same runtime rather than the defaults.
TEST_P(DynamicModulesIntegrationTest, RuntimeValues) {
  config_helper_.addRuntimeOverride("test.runtime_bool", "true");
  config_helper_.addRuntimeOverride("test.runtime_int", "42");
  config_helper_.addRuntimeOverride("test.runtime_number", "0.25");
  // test.runtime_missing_* are deliberately never set, so the module gets its defaults back.

  initializeFilter("runtime_values");
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().Status()->value().getStringView());

  auto header = [&response](absl::string_view name) -> std::string {
    auto values = response->headers().get(Http::LowerCaseString(std::string(name)));
    if (values.empty()) {
      return "<missing>";
    }
    return std::string(values[0]->value().getStringView());
  };

  // Keys present in the static runtime layer override the defaults the module passed in.
  EXPECT_EQ("true", header("x-runtime-bool"));
  EXPECT_EQ("42", header("x-runtime-int"));
  EXPECT_EQ("0.25", header("x-runtime-number"));

  // Absent keys fall back to the module's own defaults rather than a zero value, and each type
  // keeps its own default.
  EXPECT_EQ("true", header("x-runtime-missing-bool"));
  EXPECT_EQ("1234", header("x-runtime-missing-int"));
  EXPECT_EQ("2.5", header("x-runtime-missing-number"));

  if (GetParam() == "go") {
    // Read on the worker thread that runs the stream: the configured value, not the default.
    EXPECT_EQ("42", header("x-worker-runtime-int"));
    EXPECT_EQ("1234", header("x-worker-runtime-missing-int"));

    // A change through the admin layer reaches the worker on the next stream, so the read is live
    // rather than a copy taken when the runtime was first registered. The change is made on the
    // main thread, as an admin request would make it, so this also runs in a build without admin.
    absl::Notification modified;
    test_server_->server().dispatcher().post([&] {
      const absl::Status status =
          test_server_->server().runtime().mergeValues({{"test.runtime_int", "43"}});
      EXPECT_TRUE(status.ok()) << status;
      modified.Notify();
    });
    modified.WaitForNotification();
    // The merge only posts the new snapshot to each worker, so wait for the workers to run it.
    test_server_->waitForWorkerThreads();
    response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);
    EXPECT_EQ("43", header("x-worker-runtime-int"));
    // The value read at config creation stays cached.
    EXPECT_EQ("42", header("x-runtime-int"));
  }
}

class DynamicModulesLoadShedPointIntegrationTest : public BaseOverloadIntegrationTest,
                                                   public DynamicModulesIntegrationTest {
public:
  // Returns a load shed point that a fake resource saturates at a pressure of 0.9.
  static envoy::config::overload::v3::LoadShedPoint
  fakeResourceLoadShedPoint(absl::string_view name) {
    envoy::config::overload::v3::LoadShedPoint load_shed_point =
        TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.9
    )EOF");
    load_shed_point.set_name(std::string(name));
    return load_shed_point;
  }

  // Configures the load shed point that the module checks through its own callbacks and the one
  // that the filter configuration names, so that each check shows in its own counter.
  void setUpLoadShedPoints(bool bypass_overload_manager) {
    setupOverloadManagerConfig(fakeResourceLoadShedPoint("test.dynamic_module_load_shed_point"));
    *overload_manager_config_.add_loadshed_points() =
        fakeResourceLoadShedPoint("test.dynamic_module_filter_load_shed_point");
    config_helper_.addConfigModifier(
        [this, bypass_overload_manager](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          *bootstrap.mutable_overload_manager() = overload_manager_config_;
          bootstrap.mutable_static_resources()->mutable_listeners(0)->set_bypass_overload_manager(
              bypass_overload_manager);
        });
  }

  // Saturates both load shed points and connects a client.
  void saturateLoadShedPoints() {
    updateResource(0.95);
    test_server_->waitForGauge("overload.test.dynamic_module_load_shed_point.scale_percent",
                               testing::Eq(100));
    test_server_->waitForGauge("overload.test.dynamic_module_filter_load_shed_point.scale_percent",
                               testing::Eq(100));
    codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  }

  // Saturates the trigger of the load shed point that the module checks.
  void initializeOverloadedLoadShedPoint(bool bypass_overload_manager,
                                         bool upstream_filter = false) {
    setUpLoadShedPoints(bypass_overload_manager);
    initializeFilter("load_shed_point", "test.dynamic_module_load_shed_point", "",
                     "type.googleapis.com/google.protobuf.StringValue", upstream_filter);
    saturateLoadShedPoints();
  }

  // Names the given load shed point on the dynamic module filter of the connection manager.
  void nameFilterLoadShedPoint(const std::string& load_shed_point) {
    config_helper_.addConfigModifier(
        [load_shed_point](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) {
          for (auto& filter : *hcm.mutable_http_filters()) {
            if (filter.name() != "envoy.extensions.filters.http.dynamic_modules") {
              continue;
            }
            envoy::extensions::filters::http::dynamic_modules::v3::DynamicModuleFilter config;
            ASSERT_TRUE(filter.typed_config().UnpackTo(&config));
            config.set_load_shed_point(load_shed_point);
            std::ignore = filter.mutable_typed_config()->PackFrom(config);
          }
        });
  }

  // Names the filter's own load shed point on the filter, so that Envoy sheds the filter's streams
  // at it, and routes ``/no_module`` around the filter.
  void initializeOverloadedFilterLoadShedPoint() {
    useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
    nameFilterLoadShedPoint("test.dynamic_module_filter_load_shed_point");
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* virtual_host = hcm.mutable_route_config()->mutable_virtual_hosts(0);
          auto* route = virtual_host->add_routes();
          route->mutable_match()->set_prefix("/no_module");
          route->mutable_route()->set_cluster("cluster_0");
          envoy::config::route::v3::FilterConfig disabled;
          disabled.set_disabled(true);
          std::ignore = (*route->mutable_typed_per_filter_config())
                            ["envoy.extensions.filters.http.dynamic_modules"]
                                .PackFrom(disabled);
          // Routes match in order, so this one goes ahead of the catch-all route.
          for (int i = virtual_host->routes_size() - 1; i > 0; --i) {
            virtual_host->mutable_routes()->SwapElements(i, i - 1);
          }
        });
    initializeOverloadedLoadShedPoint(/*bypass_overload_manager=*/false);
  }

  // Puts the dynamic module filter behind a composite filter that creates it only once a response
  // has the ``match-response: match`` header, with the filter's own load shed point named on it.
  void initializeOverloadedCompositeLoadShedPoint() {
    useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
    setUpLoadShedPoints(/*bypass_overload_manager=*/false);
    constexpr auto composite_config = R"EOF(
name: composite
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
  matcher:
    matcher_list:
      matchers:
      - predicate:
          single_predicate:
            input:
              name: response-header-match
              typed_config:
                "@type": type.googleapis.com/envoy.type.matcher.v3.HttpResponseHeaderMatchInput
                header_name: match-response
            value_match:
              exact: match
        on_match:
          action:
            name: composite-action
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
              typed_config:
                name: envoy.extensions.filters.http.dynamic_modules
                typed_config:
                  "@type": type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
                  dynamic_module_config:
                    name: {}
                  filter_name: load_shed_point
                  filter_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: test.dynamic_module_load_shed_point
                  load_shed_point: test.dynamic_module_filter_load_shed_point
)EOF";
    config_helper_.prependFilter(fmt::format(composite_config, setUpIntegrationTestModule()));
    initialize();
    saturateLoadShedPoints();
  }

  // Returns what the module told the upstream about whether it got the load shed point.
  std::string loadShedPointPresence() {
    const auto presence =
        upstream_request_->headers().get(Http::LowerCaseString("x-load-shed-point"));
    return presence.empty() ? "" : std::string(presence[0]->value().getStringView());
  }
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, DynamicModulesLoadShedPointIntegrationTest, DynamicModulesIntegrationTestValues,
    Extensions::DynamicModules::DynamicModuleTestLanguages::languageParamToTestName);

TEST_P(DynamicModulesLoadShedPointIntegrationTest, ShedsLoad) {
  initializeOverloadedLoadShedPoint(/*bypass_overload_manager=*/false);

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ("shed", response->body());
  test_server_->waitForCounter("overload.test.dynamic_module_load_shed_point.shed_load_count",
                               testing::Eq(1));

  updateResource(0.8);
  test_server_->waitForGauge("overload.test.dynamic_module_load_shed_point.scale_percent",
                             testing::Eq(0));
  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("present", loadShedPointPresence());
}

TEST_P(DynamicModulesLoadShedPointIntegrationTest,
       ListenerBypassingOverloadManagerGetsNoLoadShedPoint) {
  initializeOverloadedLoadShedPoint(/*bypass_overload_manager=*/true);

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("absent", loadShedPointPresence());
  EXPECT_EQ(0, test_server_->counter("overload.test.dynamic_module_load_shed_point.shed_load_count")
                   ->value());
}

TEST_P(DynamicModulesLoadShedPointIntegrationTest, UpstreamFilterGetsNoLoadShedPoint) {
  initializeOverloadedLoadShedPoint(/*bypass_overload_manager=*/false, /*upstream_filter=*/true);

  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("absent", loadShedPointPresence());
  EXPECT_EQ(0, test_server_->counter("overload.test.dynamic_module_load_shed_point.shed_load_count")
                   ->value());
}

// Envoy sheds the filter's streams at the point the filter names before the module runs, so the
// module, which would shed at its own point with the body ``shed``, never sees them, and a route
// without the filter is not shed. The two points are distinct so that each counter shows who
// checked it.
TEST_P(DynamicModulesLoadShedPointIntegrationTest, FilterShedsItsStreamsBeforeTheModuleRuns) {
  // The connection manager would add x-envoy-local-overloaded to its own overload replies, so the
  // check below tells the filter's 503 apart from those.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) { hcm.set_append_local_overload(true); });
  initializeOverloadedFilterLoadShedPoint();

  Http::TestRequestHeaderMapImpl no_module_request_headers{
      {":method", "GET"}, {":path", "/no_module"}, {":scheme", "http"}, {":authority", "host"}};
  auto response =
      sendRequestAndWaitForResponse(no_module_request_headers, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("", loadShedPointPresence());
  EXPECT_THAT(waitForAccessLog(access_log_name_, 0), testing::HasSubstr("- via_upstream"));

  response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ("envoy overloaded", response->body());
  EXPECT_TRUE(response->headers().get(Http::Headers::get().EnvoyLocalOverloaded).empty());
  EXPECT_THAT(waitForAccessLog(access_log_name_, 1), testing::HasSubstr("OM overload"));
  EXPECT_EQ(0, test_server_->counter("http.config_test.downstream_rq_overload_close")->value());
  test_server_->waitForCounter(
      "overload.test.dynamic_module_filter_load_shed_point.shed_load_count", testing::Eq(1));
  EXPECT_EQ(0, test_server_->counter("overload.test.dynamic_module_load_shed_point.shed_load_count")
                   ->value());

  updateResource(0.8);
  test_server_->waitForGauge("overload.test.dynamic_module_filter_load_shed_point.scale_percent",
                             testing::Eq(0));
  test_server_->waitForGauge("overload.test.dynamic_module_load_shed_point.scale_percent",
                             testing::Eq(0));
  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("present", loadShedPointPresence());
  EXPECT_EQ(1, test_server_
                   ->counter("overload.test.dynamic_module_filter_load_shed_point.shed_load_count")
                   ->value());
  EXPECT_EQ(0, test_server_->counter("overload.test.dynamic_module_load_shed_point.shed_load_count")
                   ->value());
}

// A composite filter that creates the filter on the response headers hands those headers to it
// first, and the filter replaces the response with its 503 there, without calling the module.
TEST_P(DynamicModulesLoadShedPointIntegrationTest, CompositeFilterShedsAtTheResponseHeaders) {
  initializeOverloadedCompositeLoadShedPoint();

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"match-response", "match"}}, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ("envoy overloaded", response->body());
  EXPECT_THAT(waitForAccessLog(access_log_name_), testing::HasSubstr("OM overload"));
  test_server_->waitForCounter(
      "overload.test.dynamic_module_filter_load_shed_point.shed_load_count", testing::Eq(1));
  EXPECT_EQ(0, test_server_->counter("overload.test.dynamic_module_load_shed_point.shed_load_count")
                   ->value());
}

// The per-route actions of an upstream composite filter create the filter as a downstream one, so
// it checks its load shed point, but it finds at its first hook that it runs in an upstream filter
// chain and serves the stream, as no upstream filter sheds.
TEST_P(DynamicModulesLoadShedPointIntegrationTest, UpstreamCompositePerRouteFilterNeverSheds) {
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  setUpLoadShedPoints(/*bypass_overload_manager=*/false);
  config_helper_.prependFilter(R"EOF(
name: composite
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.Composite
)EOF",
                               /*downstream=*/false);
  // The module checks a point that does not exist, so it never sheds the stream itself.
  const std::string per_route_config = fmt::format(R"EOF(
"@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.CompositePerRoute
matcher:
  matcher_tree:
    input:
      name: request-headers
      typed_config:
        "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
        header_name: match-header
    exact_match_map:
      map:
        match:
          action:
            name: composite-action
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
              typed_config:
                name: envoy.extensions.filters.http.dynamic_modules
                typed_config:
                  "@type": type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
                  dynamic_module_config:
                    name: {}
                  filter_name: load_shed_point
                  filter_config:
                    "@type": type.googleapis.com/google.protobuf.StringValue
                    value: test.no_such_load_shed_point
                  load_shed_point: test.dynamic_module_filter_load_shed_point
)EOF",
                                                   setUpIntegrationTestModule());
  config_helper_.addConfigModifier(
      [per_route_config](
          envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) {
        auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
        TestUtility::loadFromYaml(per_route_config,
                                  (*route->mutable_typed_per_filter_config())["composite"]);
      });
  initialize();
  saturateLoadShedPoints();

  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("match-header", "match");
  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);
  EXPECT_EQ("200", response->headers().getStatusValue());
  // The module ran, so the filter created its in-module filter at its first hook rather than
  // shedding the stream.
  EXPECT_EQ("absent", loadShedPointPresence());
  EXPECT_THAT(waitForAccessLog(access_log_name_), testing::HasSubstr("- via_upstream"));
  // The point counted the stream, since the filter checked it when the composite filter created it.
  test_server_->waitForCounter(
      "overload.test.dynamic_module_filter_load_shed_point.shed_load_count", testing::Eq(1));
}

// A local reply that an earlier filter sends reaches the shed filter on the response path first,
// and keeps its status and response code details rather than becoming the filter's 503. The point
// still counts the stream, since the filter checked it when the filter chain was created.
TEST_P(DynamicModulesLoadShedPointIntegrationTest, LocalReplyOfAnEarlierFilterPassesThrough) {
  useAccessLog("%RESPONSE_CODE% %RESPONSE_FLAGS% details=%RESPONSE_CODE_DETAILS%");
  nameFilterLoadShedPoint("test.dynamic_module_filter_load_shed_point");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        TestUtility::loadFromYaml(R"EOF(
name: local-reply-during-decode
typed_config:
  "@type": type.googleapis.com/test.integration.filters.LocalReplyDuringDecodeConfig
)EOF",
                                  *hcm.add_http_filters());
        for (int i = hcm.http_filters_size() - 1; i > 0; --i) {
          hcm.mutable_http_filters()->SwapElements(i, i - 1);
        }
      });
  initializeOverloadedLoadShedPoint(/*bypass_overload_manager=*/false);

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("500", response->headers().getStatusValue());
  const std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, testing::StartsWith("500 - details="));
  EXPECT_THAT(log, testing::Not(testing::HasSubstr("overload")));
  test_server_->waitForCounter(
      "overload.test.dynamic_module_filter_load_shed_point.shed_load_count", testing::Eq(1));
  EXPECT_EQ(0, test_server_->counter("overload.test.dynamic_module_load_shed_point.shed_load_count")
                   ->value());
}

// The overload manager of a running Envoy has no point with the name, so the listener and with it
// Envoy fail to start.
TEST_P(DynamicModulesLoadShedPointIntegrationTest, UnknownFilterLoadShedPointFailsTheListener) {
  DISABLE_IF_ADMIN_DISABLED;
  setUpLoadShedPoints(/*bypass_overload_manager=*/false);
  nameFilterLoadShedPoint("test.unknown_load_shed_point");
  EXPECT_DEATH(initializeFilter("load_shed_point", "test.dynamic_module_load_shed_point"),
               "the overload manager has no load shed point named 'test.unknown_load_shed_point'");
}

} // namespace Envoy
