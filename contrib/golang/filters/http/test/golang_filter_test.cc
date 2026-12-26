#include <cstdint>
#include <limits>
#include <memory>
#include <thread>

#include "envoy/config/core/v3/base.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/http/message_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/stream_info/stream_info_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/api/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/printers.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_format.h"
#include "contrib/golang/common/dso/test/mocks.h"
#include "contrib/golang/filters/http/source/golang_filter.h"
#include "gmock/gmock.h"

using testing::_;
using testing::AtLeast;
using testing::InSequence;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Golang {

using Envoy::StatusHelpers::HasStatus;

class TestFilter : public Filter {
public:
  using Filter::continueStatus;
  using Filter::continueStatusInternal;
  using Filter::Filter;
  DecodingProcessorState& testDecodingState() { return decoding_state_; }
  HttpRequestInternal* testReq() { return req_; }
};

namespace {

class GolangHttpFilterTest : public testing::Test {
public:
  GolangHttpFilterTest() {
    cluster_manager_.initializeThreadLocalClusters({"cluster"});

    // Avoid strict mock failures for the following calls. We want strict for other calls.
    EXPECT_CALL(decoder_callbacks_, addDecodedData(_, _))
        .Times(AtLeast(0))
        .WillRepeatedly([this](Buffer::Instance& data, bool) {
          if (decoder_callbacks_.buffer_ == nullptr) {
            decoder_callbacks_.buffer_ = std::make_unique<Buffer::OwnedImpl>();
          }
          decoder_callbacks_.buffer_->move(data);
        });

    EXPECT_CALL(decoder_callbacks_, activeSpan()).Times(AtLeast(0));
    EXPECT_CALL(decoder_callbacks_, decodingBuffer()).Times(AtLeast(0));
    EXPECT_CALL(decoder_callbacks_, route()).Times(AtLeast(0));

    EXPECT_CALL(encoder_callbacks_, addEncodedData(_, _))
        .Times(AtLeast(0))
        .WillRepeatedly([this](Buffer::Instance& data, bool) {
          if (encoder_callbacks_.buffer_ == nullptr) {
            encoder_callbacks_.buffer_ = std::make_unique<Buffer::OwnedImpl>();
          }
          encoder_callbacks_.buffer_->move(data);
        });
    EXPECT_CALL(encoder_callbacks_, activeSpan()).Times(AtLeast(0));
    EXPECT_CALL(encoder_callbacks_, encodingBuffer()).Times(AtLeast(0));
    EXPECT_CALL(decoder_callbacks_, streamInfo()).Times(testing::AnyNumber());
  }

  ~GolangHttpFilterTest() override {
    if (filter_ != nullptr) {
      filter_->onDestroy();
    }
    Dso::DsoManager<Dso::HttpFilterDsoImpl>::cleanUpForTest();
  }

  absl::Status setupWithStatus(const std::string& lib_id, const std::string& lib_path,
                               const std::string& plugin_name) {
    const auto yaml_fmt = R"EOF(
    library_id: %s
    library_path: %s
    plugin_name: %s
    plugin_config:
      "@type": type.googleapis.com/xds.type.v3.TypedStruct
      type_url: typexx
      value:
          key: value
          int: 10
          invalid: "invalid"
    )EOF";

    auto yaml_string = absl::StrFormat(yaml_fmt, lib_id, lib_path, plugin_name);
    envoy::extensions::filters::http::golang::v3alpha::Config proto_config;
    TestUtility::loadFromYaml(yaml_string, proto_config);

    envoy::extensions::filters::http::golang::v3alpha::ConfigsPerRoute per_route_proto_config;
    setupDso(lib_id, lib_path, plugin_name);
    RETURN_IF_NOT_OK(setupConfig(proto_config, per_route_proto_config, plugin_name));
    setupFilter(plugin_name);
    return absl::OkStatus();
  }

  void setup(const std::string& lib_id, const std::string& lib_path,
             const std::string& plugin_name) {
    ASSERT_TRUE(setupWithStatus(lib_id, lib_path, plugin_name).ok());
  }

  std::string genSoPath() {
    return TestEnvironment::substitute(
        "{{ test_rundir }}/contrib/golang/filters/http/test/test_data/plugins.so");
  }

  void setupDso(std::string id, std::string path, std::string plugin_name) {
    Dso::DsoManager<Dso::HttpFilterDsoImpl>::load(id, path, plugin_name);
  }

  absl::Status setupConfig(
      envoy::extensions::filters::http::golang::v3alpha::Config& proto_config,
      envoy::extensions::filters::http::golang::v3alpha::ConfigsPerRoute& per_route_proto_config,
      std::string plugin_name) {
    // Setup filter config for Golang filter.
    config_ = std::make_shared<FilterConfig>(
        proto_config, Dso::DsoManager<Dso::HttpFilterDsoImpl>::getDsoByPluginName(plugin_name), "",
        context_);
    RETURN_IF_NOT_OK(config_->newGoPluginConfig());
    // Setup per route config for Golang filter.
    per_route_config_ =
        std::make_shared<FilterConfigPerRoute>(per_route_proto_config, server_factory_context_);
    return absl::OkStatus();
  }

  void setupFilter(const std::string& plugin_name) {
    Event::SimulatedTimeSystem test_time;
    test_time.setSystemTime(std::chrono::microseconds(1583879145572237));

    filter_ = std::make_unique<TestFilter>(
        config_, Dso::DsoManager<Dso::HttpFilterDsoImpl>::getDsoByPluginName(plugin_name), 0);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  void setupMetadata(const std::string& yaml) {
    TestUtility::loadFromYaml(yaml, metadata_);
    ON_CALL(*decoder_callbacks_.route_, metadata()).WillByDefault(testing::ReturnRef(metadata_));
  }

  NiceMock<Server::Configuration::MockFactoryContext> context_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  NiceMock<Api::MockApi> api_;
  Upstream::MockClusterManager cluster_manager_;
  std::shared_ptr<FilterConfig> config_;
  std::shared_ptr<FilterConfigPerRoute> per_route_config_;
  std::unique_ptr<TestFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  envoy::config::core::v3::Metadata metadata_;
  std::shared_ptr<NiceMock<Envoy::Ssl::MockConnectionInfo>> ssl_;
  NiceMock<Envoy::Network::MockConnection> connection_;
  NiceMock<Envoy::StreamInfo::MockStreamInfo> stream_info_;
  Tracing::MockSpan child_span_;
  Stats::TestUtil::TestStore stats_store_;

  const std::string PASSTHROUGH{"passthrough"};
  const std::string ROUTECONFIG{"routeconfig"};
};

// request that is headers only.
TEST_F(GolangHttpFilterTest, ScriptHeadersOnlyRequestHeadersOnly) {
  InSequence s;
  setup(PASSTHROUGH, genSoPath(), PASSTHROUGH);

  Http::TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(request_headers, true));
  EXPECT_EQ(0, stats_store_.counter("test.golang.errors").value());
}

// setHeader at wrong stage
TEST_F(GolangHttpFilterTest, SetHeaderAtWrongStage) {
  InSequence s;
  setup(PASSTHROUGH, genSoPath(), PASSTHROUGH);
  auto req = new HttpRequestInternal(*filter_);

  EXPECT_EQ(CAPINotInGo, filter_->setHeader(req->decodingState(), "foo", "bar", HeaderSet));

  delete req;
}

// invalid config for routeconfig filter
TEST_F(GolangHttpFilterTest, InvalidConfigForRouteConfigFilter) {
  InSequence s;
  auto status = setupWithStatus(ROUTECONFIG, genSoPath(), ROUTECONFIG);
  EXPECT_THAT(status, HasStatus(absl::StatusCode::kInvalidArgument,
                                testing::HasSubstr("golang filter failed to parse plugin config")));
}

// Regression test for https://github.com/envoyproxy/envoy/issues/44320.
TEST_F(GolangHttpFilterTest, BufferedDataAfterDestroyDuringContinue) {
  auto dso_lib = std::make_shared<NiceMock<Dso::MockHttpFilterDsoImpl>>();
  ON_CALL(*dso_lib, envoyGoFilterNewHttpPluginConfig(_)).WillByDefault(Return(1));
  ON_CALL(*dso_lib, envoyGoFilterOnHttpHeader(_, _, _, _))
      .WillByDefault(Return(static_cast<uint64_t>(GolangStatus::Running)));

  bool destroyed = false;
  bool data_called_after_destroy = false;
  ON_CALL(*dso_lib, envoyGoFilterOnHttpData(_, _, _, _))
      .WillByDefault(
          [&destroyed, &data_called_after_destroy](processState*, GoUint64, GoUint64, GoUint64) {
            if (destroyed) {
              data_called_after_destroy = true;
            }
            return static_cast<uint64_t>(GolangStatus::Continue);
          });
  ON_CALL(*dso_lib, envoyGoFilterOnHttpDestroy(_, _))
      .WillByDefault([&destroyed](httpRequest*, int) { destroyed = true; });

  const auto yaml = R"EOF(
    library_id: test
    library_path: test
    plugin_name: test
    )EOF";
  envoy::extensions::filters::http::golang::v3alpha::Config proto_config;
  TestUtility::loadFromYaml(yaml, proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> mock_context;
  auto config = std::make_shared<FilterConfig>(proto_config, dso_lib, "", mock_context);
  ASSERT_TRUE(config->newGoPluginConfig().ok());

  Network::Address::InstanceConstSharedPtr addr(
      (*Network::Address::PipeInstance::create("/test/test.sock")).release());
  NiceMock<Http::MockStreamDecoderFilterCallbacks> mock_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> mock_enc_callbacks;
  NiceMock<Envoy::Network::MockConnection> mock_connection;
  ON_CALL(mock_callbacks, connection())
      .WillByDefault(Return(OptRef<const Network::Connection>{mock_connection}));
  mock_connection.stream_info_.downstream_connection_info_provider_->setRemoteAddress(addr);
  mock_connection.stream_info_.downstream_connection_info_provider_->setLocalAddress(addr);
  EXPECT_CALL(mock_callbacks.dispatcher_, isThreadSafe()).WillRepeatedly(Return(true));

  auto filter = std::make_shared<TestFilter>(config, dso_lib, 0);
  filter->setDecoderFilterCallbacks(mock_callbacks);
  filter->setEncoderFilterCallbacks(mock_enc_callbacks);

  Http::TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter->decodeHeaders(request_headers, false));

  Buffer::OwnedImpl body("request body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter->decodeData(body, false));

  EXPECT_CALL(mock_callbacks, continueDecoding()).WillOnce([&filter]() { filter->onDestroy(); });

  filter->continueStatusInternal(filter->testDecodingState(), GolangStatus::Continue);

  EXPECT_FALSE(data_called_after_destroy)
      << "envoyGoFilterOnHttpData must not be called after onDestroy";

  ASSERT_NE(nullptr, filter->testReq());
  delete filter->testReq();
}

// Regression test for #44704: when the Go plugin calls continueStatus() from inside
// the OnHttpHeader cgo callback, the call must post to the dispatcher rather than
// transition the C++ state machine inline; otherwise handleHeaderGolangStatus trips
// its ASSERT(filterState == ProcessingHeader) once the cgo call returns.
TEST_F(GolangHttpFilterTest, ContinueStatusFromInsideHeaderCgoCallbackPostsToDispatcher) {
  auto dso_lib = std::make_shared<NiceMock<Dso::MockHttpFilterDsoImpl>>();
  ON_CALL(*dso_lib, envoyGoFilterNewHttpPluginConfig(_)).WillByDefault(Return(1));

  const auto yaml = R"EOF(
    library_id: test
    library_path: test
    plugin_name: test
    )EOF";
  envoy::extensions::filters::http::golang::v3alpha::Config proto_config;
  TestUtility::loadFromYaml(yaml, proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> mock_context;
  auto config = std::make_shared<FilterConfig>(proto_config, dso_lib, "", mock_context);
  ASSERT_TRUE(config->newGoPluginConfig().ok());

  NiceMock<Http::MockStreamDecoderFilterCallbacks> mock_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> mock_enc_callbacks;
  NiceMock<Envoy::Network::MockConnection> mock_connection;
  auto addr = (*Network::Address::PipeInstance::create("/test/test.sock")).release();
  Network::Address::InstanceConstSharedPtr addr_ptr(addr);
  ON_CALL(mock_callbacks, connection())
      .WillByDefault(Return(OptRef<const Network::Connection>{mock_connection}));
  mock_connection.stream_info_.downstream_connection_info_provider_->setRemoteAddress(addr_ptr);
  mock_connection.stream_info_.downstream_connection_info_provider_->setLocalAddress(addr_ptr);

  EXPECT_CALL(mock_callbacks.dispatcher_, isThreadSafe()).WillRepeatedly(Return(true));

  // Capture the posted closure instead of running it inline (the default
  // MockDispatcher::post() ON_CALL invokes the callback synchronously, which would
  // defeat the point of the regression test).
  Event::PostCb captured_post;
  EXPECT_CALL(mock_callbacks.dispatcher_, post(_)).WillOnce([&captured_post](Event::PostCb cb) {
    captured_post = std::move(cb);
  });

  auto filter = std::make_shared<TestFilter>(config, dso_lib, 0);
  filter->setDecoderFilterCallbacks(mock_callbacks);
  filter->setEncoderFilterCallbacks(mock_enc_callbacks);

  EXPECT_CALL(*dso_lib, envoyGoFilterOnHttpHeader(_, _, _, _))
      .WillOnce([&filter](processState*, int, int, uint64_t) -> uint64_t {
        auto status = filter->continueStatus(filter->testDecodingState(), GolangStatus::Continue);
        EXPECT_EQ(CAPIStatus::CAPIOK, status);
        return static_cast<uint64_t>(GolangStatus::Running);
      });

  // No inline continueDecoding while the cgo frame is on the stack: state must still
  // be ProcessingHeader when handleHeaderGolangStatus runs.
  EXPECT_CALL(mock_callbacks, continueDecoding()).Times(0);

  Http::TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter->decodeHeaders(request_headers, false));
  EXPECT_TRUE(captured_post != nullptr) << "continueStatus must defer via dispatcher.post()";

  filter->onDestroy();
  delete filter->testReq();
}

// A Go thread that continues the filter must not go through the stream's filter callbacks to
// find the dispatcher: they are owned by the stream, which the worker thread may be destroying.
TEST_F(GolangHttpFilterTest, ContinueStatusFromGoThreadDoesNotUseFilterCallbacks) {
  auto dso_lib = std::make_shared<NiceMock<Dso::MockHttpFilterDsoImpl>>();
  ON_CALL(*dso_lib, envoyGoFilterNewHttpPluginConfig(_)).WillByDefault(Return(1));

  const auto yaml = R"EOF(
    library_id: test
    library_path: test
    plugin_name: test
    )EOF";
  envoy::extensions::filters::http::golang::v3alpha::Config proto_config;
  TestUtility::loadFromYaml(yaml, proto_config);
  NiceMock<Server::Configuration::MockFactoryContext> mock_context;
  auto config = std::make_shared<FilterConfig>(proto_config, dso_lib, "", mock_context);
  ASSERT_TRUE(config->newGoPluginConfig().ok());

  NiceMock<Http::MockStreamDecoderFilterCallbacks> mock_callbacks;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> mock_enc_callbacks;
  NiceMock<Envoy::Network::MockConnection> mock_connection;
  auto addr = (*Network::Address::PipeInstance::create("/test/test.sock")).release();
  Network::Address::InstanceConstSharedPtr addr_ptr(addr);
  ON_CALL(mock_callbacks, connection())
      .WillByDefault(Return(OptRef<const Network::Connection>{mock_connection}));
  mock_connection.stream_info_.downstream_connection_info_provider_->setRemoteAddress(addr_ptr);
  mock_connection.stream_info_.downstream_connection_info_provider_->setLocalAddress(addr_ptr);

  auto filter = std::make_shared<TestFilter>(config, dso_lib, 0);
  filter->setDecoderFilterCallbacks(mock_callbacks);
  filter->setEncoderFilterCallbacks(mock_enc_callbacks);

  // Go keeps processing the headers, as it would in a goroutine.
  EXPECT_CALL(*dso_lib, envoyGoFilterOnHttpHeader(_, _, _, _))
      .WillOnce(Return(static_cast<uint64_t>(GolangStatus::Running)));
  Http::TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter->decodeHeaders(request_headers, false));

  // Capture the post rather than running it inline.
  Event::PostCb captured_post;
  EXPECT_CALL(mock_callbacks.dispatcher_, post(_)).WillOnce([&captured_post](Event::PostCb cb) {
    captured_post = std::move(cb);
  });
  EXPECT_CALL(mock_callbacks, dispatcher()).Times(0);
  EXPECT_CALL(mock_enc_callbacks, dispatcher()).Times(0);

  CAPIStatus status = CAPIStatus::CAPIInternalFailure;
  std::thread go_thread([&filter, &status] {
    status = filter->continueStatus(filter->testDecodingState(), GolangStatus::Continue);
  });
  go_thread.join();

  EXPECT_EQ(CAPIStatus::CAPIOK, status);
  EXPECT_TRUE(captured_post != nullptr);
  testing::Mock::VerifyAndClearExpectations(&mock_callbacks);
  testing::Mock::VerifyAndClearExpectations(&mock_enc_callbacks);

  // Once the filter is destroyed, nothing more is posted.
  filter->onDestroy();
  std::thread late_go_thread([&filter, &status] {
    status = filter->continueStatus(filter->testDecodingState(), GolangStatus::Continue);
  });
  late_go_thread.join();
  EXPECT_EQ(CAPIStatus::CAPIFilterIsDestroy, status);

  delete filter->testReq();
}

class GolangMemoryLimitTest : public testing::Test {
public:
  static constexpr GoInt64 NoLimit = std::numeric_limits<GoInt64>::max();

  GolangMemoryLimitTest() : dso_lib_(std::make_shared<NiceMock<Dso::MockHttpFilterDsoImpl>>()) {
    ON_CALL(*dso_lib_, envoyGoFilterNewHttpPluginConfig(_)).WillByDefault(Return(1));
    ON_CALL(*dso_lib_, memoryLimitSupported()).WillByDefault(Return(true));
    // Stands in for the Go runtime, like debug.SetMemoryLimit: sets the limit and returns the
    // previous one.
    ON_CALL(*dso_lib_, envoyGoFilterSetMemoryLimit(_)).WillByDefault([this](GoInt64 limit) {
      const GoInt64 previous = go_limit_;
      go_limit_ = limit;
      return previous;
    });
  }

  std::shared_ptr<FilterConfig> createConfig(const std::string& extra_yaml,
                                             const std::string& library_id = "test") {
    const std::string yaml = absl::StrFormat(R"EOF(
    library_id: %s
    library_path: test
    plugin_name: test
    %s)EOF",
                                             library_id, extra_yaml);
    envoy::extensions::filters::http::golang::v3alpha::Config proto_config;
    TestUtility::loadFromYaml(yaml, proto_config);
    return std::make_shared<FilterConfig>(proto_config, dso_lib_, "", context_);
  }

  // Creates a config as a config update does, and expects the plugin to accept it.
  std::shared_ptr<FilterConfig> loadConfig(const std::string& extra_yaml,
                                           const std::string& library_id = "test") {
    auto config = createConfig(extra_yaml, library_id);
    EXPECT_TRUE(config->newGoPluginConfig().ok());
    return config;
  }

  std::shared_ptr<NiceMock<Dso::MockHttpFilterDsoImpl>> dso_lib_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
  GoInt64 go_limit_{NoLimit};
};

// The limit is set once the plugin has accepted its config, and lasts as long as the config.
TEST_F(GolangMemoryLimitTest, LimitLastsAsLongAsConfig) {
  ON_CALL(*dso_lib_, envoyGoFilterNewHttpPluginConfig(_)).WillByDefault([this](httpConfig*) {
    EXPECT_EQ(NoLimit, go_limit_);
    return GoUint64{1};
  });
  std::shared_ptr<FilterConfig> config;
  EXPECT_LOG_CONTAINS("info", "memory limit of library test changed from none to 1048576 bytes",
                      { config = loadConfig("library_memory_limit_bytes: 1048576"); });
  EXPECT_EQ(1048576, go_limit_);

  EXPECT_LOG_CONTAINS("info", "memory limit of library test changed from 1048576 bytes to none",
                      { config.reset(); });
  EXPECT_EQ(NoLimit, go_limit_);
}

// An update whose plugin config is rejected leaves the active config's limit alone.
TEST_F(GolangMemoryLimitTest, RejectedPluginConfigLeavesLimitAlone) {
  auto active = loadConfig("library_memory_limit_bytes: 1048576");

  ON_CALL(*dso_lib_, envoyGoFilterNewHttpPluginConfig(_)).WillByDefault(Return(0));
  auto rejected = createConfig("library_memory_limit_bytes: 0");
  EXPECT_FALSE(rejected->newGoPluginConfig().ok());
  EXPECT_EQ(1048576, go_limit_);
  rejected.reset();
  EXPECT_EQ(1048576, go_limit_);
}

// When Envoy rejects an update for another reason after the plugin accepted its config, the
// update's config is destroyed, and the active config's limit comes back.
TEST_F(GolangMemoryLimitTest, UpdateRejectedLaterRestoresActiveLimit) {
  auto active = loadConfig("library_memory_limit_bytes: 1048576");
  auto rejected = loadConfig("library_memory_limit_bytes: 0");
  EXPECT_EQ(NoLimit, go_limit_);

  rejected.reset();
  EXPECT_EQ(1048576, go_limit_);
}

// After an update, destroying the old config once it drains keeps the new config's limit.
TEST_F(GolangMemoryLimitTest, DestroyingOlderConfigKeepsNewestLimit) {
  auto old_config = loadConfig("library_memory_limit_bytes: 1048576");
  auto new_config = loadConfig("library_memory_limit_bytes: 2097152");
  EXPECT_EQ(2097152, go_limit_);

  old_config.reset();
  EXPECT_EQ(2097152, go_limit_);
  new_config.reset();
  EXPECT_EQ(NoLimit, go_limit_);
}

// Once no config sets a limit, the Go runtime gets back the limit it had before, such as one from
// GOMEMLIMIT.
TEST_F(GolangMemoryLimitTest, RemovingFieldRestoresOriginalLimit) {
  go_limit_ = 4194304;
  auto config = loadConfig("library_memory_limit_bytes: 1048576");
  EXPECT_EQ(1048576, go_limit_);

  auto without_limit = loadConfig("");
  EXPECT_EQ(1048576, go_limit_);
  config.reset();
  EXPECT_EQ(4194304, go_limit_);
}

// A limit of 0 that the Go runtime had before comes back as 0, not as no limit.
TEST_F(GolangMemoryLimitTest, RestoresOriginalZeroLimit) {
  go_limit_ = 0;
  auto config = loadConfig("library_memory_limit_bytes: 1048576");
  EXPECT_EQ(1048576, go_limit_);
  config.reset();
  EXPECT_EQ(0, go_limit_);
}

// Two library ids that load the same file share one Go runtime, so they share one limit. Here
// both configs use the same Dso, so they see the same dlopen handle.
TEST_F(GolangMemoryLimitTest, LibraryIdsOfOneRuntimeShareLimit) {
  auto first = loadConfig("library_memory_limit_bytes: 1048576", "first");
  auto second = loadConfig("library_memory_limit_bytes: 2097152", "second");
  EXPECT_EQ(2097152, go_limit_);

  first.reset();
  EXPECT_EQ(2097152, go_limit_);
  second.reset();
  EXPECT_EQ(NoLimit, go_limit_);
}

// A value of 0 removes the limit.
TEST_F(GolangMemoryLimitTest, ZeroRemovesLimit) {
  go_limit_ = 1048576;
  auto config = loadConfig("library_memory_limit_bytes: 0");
  EXPECT_EQ(NoLimit, go_limit_);
}

// Setting the limit the library already has logs nothing.
TEST_F(GolangMemoryLimitTest, UnchangedLimitIsNotLogged) {
  go_limit_ = 1048576;
  EXPECT_LOG_NOT_CONTAINS("info", "memory limit of library",
                          { auto config = loadConfig("library_memory_limit_bytes: 1048576"); });
}

// Without the field, the Go runtime's limit is left alone.
TEST_F(GolangMemoryLimitTest, UnsetLeavesRuntimeAlone) {
  EXPECT_CALL(*dso_lib_, envoyGoFilterSetMemoryLimit(_)).Times(0);
  auto config = loadConfig("");
  config.reset();
  EXPECT_EQ(NoLimit, go_limit_);
}

// A library built with an older Go SDK still loads, without a limit.
TEST_F(GolangMemoryLimitTest, UnsupportedLibraryLoadsWithoutLimit) {
  ON_CALL(*dso_lib_, memoryLimitSupported()).WillByDefault(Return(false));
  EXPECT_CALL(*dso_lib_, envoyGoFilterSetMemoryLimit(_)).Times(0);
  std::shared_ptr<FilterConfig> config;
  EXPECT_LOG_CONTAINS("warn", "does not support library_memory_limit_bytes",
                      { config = loadConfig("library_memory_limit_bytes: 1048576"); });
  EXPECT_EQ(1, config->stats().memory_limit_unsupported_.value());
}

} // namespace
} // namespace Golang
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
