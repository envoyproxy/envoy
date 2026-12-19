#include <string>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/overload/v3/overload.pb.h"

#include "test/integration/http_integration.h"
#include "test/integration/utility.h"
#include "test/test_common/environment.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

using testing::Eq;
using testing::Ge;
using testing::Lt;

constexpr absl::string_view PressureRuntimeKey = "test.dynamic_module_monitor.pressure";
constexpr char MemoryReservedBytesStat[] =
    "dynamic_modules.memory.reserved_bytes.module_name.memory_tracking_integration_test";
constexpr char MemoryRefusedAllocationsStat[] =
    "dynamic_modules.memory.refused_allocations.module_name.memory_tracking_integration_test";
constexpr char MemoryLimitBytesStat[] =
    "dynamic_modules.memory.limit_bytes.module_name.memory_tracking_integration_test";

class DynamicModuleResourceMonitorIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  DynamicModuleResourceMonitorIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {
    TestEnvironment::setEnvVar(
        "ENVOY_DYNAMIC_MODULES_SEARCH_PATH",
        TestEnvironment::substitute(
            "{{ test_rundir }}/test/extensions/dynamic_modules/test_data/rust"),
        1);
  }

  // Monitors the dynamic_module_monitor resource with the given module implementation, which reads
  // its pressure from the runtime, and adds the given overload manager fields.
  void initializeOverloadManager(const std::string& resource_monitor_name,
                                 const std::string& overload_manager_fields) {
    initializeOverloadManager(resource_monitor_name, std::string(PressureRuntimeKey),
                              overload_manager_fields);
  }

  void initializeOverloadManager(const std::string& resource_monitor_name,
                                 const std::string& resource_monitor_config,
                                 const std::string& overload_manager_fields) {
    initializeOverloadManager("resource_monitor_test", resource_monitor_name,
                              resource_monitor_config, overload_manager_fields);
  }

  // Loads the module of the monitor with the given memory_limit_bytes, unless it is empty.
  void initializeOverloadManager(const std::string& module_name,
                                 const std::string& resource_monitor_name,
                                 const std::string& resource_monitor_config,
                                 const std::string& overload_manager_fields,
                                 const std::string& memory_limit_bytes = "") {
    const std::string yaml = absl::StrCat(
        R"EOF(
refresh_interval: 0.01s
resource_monitors:
- name: dynamic_module_monitor
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor
    dynamic_module_config:
      name: )EOF",
        module_name, R"EOF(
      do_not_close: true)EOF",
        memory_limit_bytes.empty() ? "" : "\n      memory_limit_bytes: ", memory_limit_bytes,
        R"EOF(
    resource_monitor_name: )EOF",
        resource_monitor_name, R"EOF(
    resource_monitor_config:
      "@type": type.googleapis.com/google.protobuf.StringValue
      value: ")EOF",
        resource_monitor_config, "\"\n", overload_manager_fields);
    initializeWithOverloadManager(yaml);
  }

  void initializeWithOverloadManager(const std::string& yaml) {
    const auto overload_manager =
        TestUtility::parseYaml<envoy::config::overload::v3::OverloadManager>(yaml);
    config_helper_.addConfigModifier(
        [overload_manager](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          *bootstrap.mutable_overload_manager() = overload_manager;
        });
    initialize();
  }

  void setPressure(double pressure) {
    BufferingStreamDecoderPtr response = IntegrationUtil::makeSingleRequest(
        lookupPort("admin"), "POST",
        absl::StrCat("/runtime_modify?", PressureRuntimeKey, "=", pressure), "",
        downstreamProtocol(), version_);
    ASSERT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  void expectOverloadedResponse() {
    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("503", response->headers().getStatusValue());
    EXPECT_EQ("envoy overloaded", response->body());
    codec_client_->close();
  }

  // Monitors the memory of the given module with the given configuration of its memory monitor,
  // and loads the module of the monitor with the given memory_limit_bytes, unless it is empty. The
  // HTTP filter of the same module answers every request, so that the filters and the resource
  // monitor share the module and its allocator. The dynamic_modules.memory statistics refresh at
  // the stats flush interval of 100 ms.
  void initializeMemoryMonitor(const std::string& module_name,
                               const std::string& resource_monitor_config,
                               const std::string& memory_limit_bytes = "") {
    addMemoryFilter(module_name, "");
    initializeOverloadManager(module_name, "memory", resource_monitor_config, "",
                              memory_limit_bytes);
  }

  // Adds the HTTP filter of the given module that retains memory, which checks the load shed point
  // with the given name before it retains memory, unless the name is empty. The
  // dynamic_modules.memory statistics refresh at the stats flush interval of 100 ms.
  void addMemoryFilter(const std::string& module_name, const std::string& load_shed_point_name) {
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      bootstrap.mutable_stats_flush_interval()->set_nanos(100 * 1000 * 1000);
    });
    config_helper_.prependFilter(fmt::format(R"EOF(
name: envoy.extensions.filters.http.dynamic_modules
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
  dynamic_module_config:
    name: {}
  filter_name: memory
  filter_config:
    "@type": type.googleapis.com/google.protobuf.StringValue
    value: "{}"
)EOF",
                                             module_name, load_shed_point_name));
  }

  // Monitors the memory that the given module reports, with both the memory limit that the
  // configuration of the monitor requests for the module and the heap size of the monitor set to
  // the given value, and adds the given overload manager fields. The refresh interval of 60 s
  // leaves the load shed points as the only readers of the monitor during a test.
  void initializeMemoryUsageMonitor(const std::string& module_name,
                                    const std::string& memory_limit_bytes,
                                    const std::string& overload_manager_fields) {
    initializeWithOverloadManager(absl::StrCat(R"EOF(
refresh_interval: 60s
resource_monitors:
- name: dynamic_module_monitor
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor
    dynamic_module_config:
      name: )EOF",
                                               module_name, R"EOF(
      do_not_close: true
      memory_limit_bytes: )EOF",
                                               memory_limit_bytes, R"EOF(
    memory_usage:
      max_heap_size_bytes: )EOF",
                                               memory_limit_bytes, "\n", overload_manager_fields));
  }

  // Sends a request with the given header to the HTTP filter of the module and expects the reply to
  // have the given status.
  void expectReply(const std::string& header, const std::string& value, absl::string_view status) {
    Http::TestRequestHeaderMapImpl headers = default_request_headers_;
    headers.addCopy(header, value);
    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto response = codec_client_->makeHeaderOnlyRequest(headers);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(status, response->headers().getStatusValue());
    codec_client_->close();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, DynamicModuleResourceMonitorIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(DynamicModuleResourceMonitorIntegrationTest, RecordsPressure) {
  DISABLE_IF_ADMIN_DISABLED;
  initializeOverloadManager("runtime_pressure", "");

  setPressure(0.42);
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Eq(42));

  // A pressure above 1 is recorded as 1.
  setPressure(3.5);
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Eq(100));
}

TEST_P(DynamicModuleResourceMonitorIntegrationTest, ShedsLoadAtLoadShedPoint) {
  DISABLE_IF_ADMIN_DISABLED;
  initializeOverloadManager("runtime_pressure", R"EOF(
loadshed_points:
- name: envoy.load_shed_points.http_connection_manager_decode_headers
  triggers:
  - name: dynamic_module_monitor
    threshold:
      value: 0.9
)EOF");

  setPressure(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.scale_percent",
      Eq(100));
  expectOverloadedResponse();
  test_server_->waitForCounter(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.shed_load_count",
      Eq(1));
}

TEST_P(DynamicModuleResourceMonitorIntegrationTest, ReportsPendingUpdatesFromModuleThread) {
  DISABLE_IF_ADMIN_DISABLED;
  initializeOverloadManager("pending_runtime_pressure", "");

  setPressure(0.6);
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Eq(60));
}

TEST_P(DynamicModuleResourceMonitorIntegrationTest, ShedsLoadWithSynchronousFeedback) {
  // The module accepts two requests and reports full pressure afterwards.
  initializeOverloadManager("admission", "2", R"EOF(
loadshed_points:
- name: envoy.load_shed_points.http_connection_manager_decode_headers
  triggers:
  - name: dynamic_module_monitor
    threshold:
      value: 1.0
)EOF");

  for (int i = 0; i < 2; ++i) {
    SCOPED_TRACE(i);
    codec_client_ = makeHttpConnection(lookupPort("http"));
    auto response =
        sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
    EXPECT_EQ("200", response->headers().getStatusValue());
    codec_client_->close();
  }
  expectOverloadedResponse();
  test_server_->waitForCounter(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.shed_load_count",
      Eq(1));
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Eq(100));
}

TEST_P(DynamicModuleResourceMonitorIntegrationTest, ReportsMemoryRetainedByFilters) {
  initializeMemoryMonitor("memory_tracking_integration_test", "1048576");

  expectReply("x-retain-bytes", "786432", "200");
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Ge(75));
  test_server_->waitForGauge(MemoryReservedBytesStat, Ge(786432));

  expectReply("x-release", "true", "200");
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Lt(10));
  // The gauge also counts the credit that the threads of the module hold, which is far less than
  // the memory released.
  test_server_->waitForGauge(MemoryReservedBytesStat, Lt(786432));
}

TEST_P(DynamicModuleResourceMonitorIntegrationTest, RefusesMemoryBeyondHardLimit) {
  initializeMemoryMonitor("memory_tracking_integration_test", "1048576", "2097152");
  test_server_->waitForGauge(MemoryLimitBytesStat, Eq(2097152));

  // The budget does not refuse allocations, so the module can retain more than it.
  expectReply("x-retain-bytes", "1572864", "200");
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Eq(100));
  test_server_->waitForGauge(MemoryReservedBytesStat, Ge(1572864));

  // The module stays loaded between the tests of this binary, and the counter counts only the
  // refusals since this server loaded it.
  expectReply("x-retain-bytes", "1048576", "507");
  test_server_->waitForCounter(MemoryRefusedAllocationsStat, Eq(1));
  expectReply("x-release", "true", "200");
  test_server_->waitForGauge("overload.dynamic_module_monitor.pressure", Lt(10));
}

// Runs after RefusesMemoryBeyondHardLimit in the order of this file. The module stays loaded
// between the tests of this binary, and Envoy removed the hard limit of that test when its server
// released the configurations that requested it, so the module retains more than that limit.
TEST_P(DynamicModuleResourceMonitorIntegrationTest, RemovesTheHardLimitWithItsConfigurations) {
  initializeMemoryMonitor("memory_tracking_integration_test", "1048576");
  test_server_->waitForGauge(MemoryLimitBytesStat, Eq(0));

  expectReply("x-retain-bytes", "3145728", "200");
  expectReply("x-release", "true", "200");
}

TEST_P(DynamicModuleResourceMonitorIntegrationTest, ShedsLoadOnModuleMemoryUsage) {
  // The monitor needs no resource monitor in the module. Its pressure is the memory of the module
  // over its 4 MiB heap size, which is also the limit that its configuration requests, and the
  // filter of the same module checks a load shed point on it before it retains memory, which sheds
  // every request that would retain memory from 70% of the limit.
  addMemoryFilter("memory_tracking_integration_test", "memory_tracking.retain");
  initializeMemoryUsageMonitor("memory_tracking_integration_test", "4194304", R"EOF(
loadshed_points:
- name: memory_tracking.retain
  triggers:
  - name: dynamic_module_monitor
    scaled:
      scaling_threshold: 0.5
      saturation_threshold: 0.7
)EOF");
  test_server_->waitForGauge(MemoryLimitBytesStat, Eq(4194304));

  // No refresh runs during the test, so each decision below reads the memory of the module on the
  // shed path itself.
  expectReply("x-retain-bytes", "3145728", "200");
  EXPECT_EQ(0, test_server_->counter("overload.memory_tracking.retain.shed_load_count")->value());

  // The memory is above 70% of the limit, so the load shed point sheds the next retention.
  expectReply("x-retain-bytes", "1024", "503");
  test_server_->waitForCounter("overload.memory_tracking.retain.shed_load_count", Eq(1));

  // A release is never shed, and the next retention reads the lower memory right away.
  expectReply("x-release", "true", "200");
  expectReply("x-retain-bytes", "1024", "200");
  EXPECT_EQ(1, test_server_->counter("overload.memory_tracking.retain.shed_load_count")->value());
  expectReply("x-release", "true", "200");
}

} // namespace
} // namespace Envoy
