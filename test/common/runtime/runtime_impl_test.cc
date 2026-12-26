#include <memory>
#include <string>
#include <utility>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/runtime/extensible_runtime.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/service/runtime/v3/rtds.pb.h"
#include "envoy/type/v3/percent.pb.h"

#include "source/common/config/runtime_utility.h"
#include "source/common/runtime/extensible_runtime.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/singleton/threadsafe_singleton.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/common.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/filesystem/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/protobuf/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/environment.h"
#include "test/test_common/file_system_for_test.h"
#include "test/test_common/logging.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/flags/declare.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#ifdef ENVOY_ENABLE_QUIC
#include "quiche/common/platform/api/quiche_flags.h"
#endif

ABSL_DECLARE_FLAG(bool, envoy_reloadable_features_test_feature_false);
ABSL_DECLARE_FLAG(bool, envoy_reloadable_features_test_feature_true);

using testing::_;
using testing::ElementsAre;
using testing::MockFunction;
using testing::NiceMock;
using testing::Ref;
using testing::Return;

namespace Envoy {
namespace Runtime {
namespace {

// Setup test data files.
void setupTestFilesystem() {
  const std::string test_data = "test/common/runtime/test_data";
  const std::string src_dir = TestEnvironment::runfilesPath(test_data);
  const std::string temp_dir = TestEnvironment::temporaryPath(test_data);
  TestEnvironment::removePath(temp_dir);

  for (const std::string& src_file : TestUtility::listFiles(src_dir, true)) {
    const std::string rel_path = src_file.substr(src_dir.length() + 1);
    const std::string dst_file = absl::StrCat(temp_dir, "/", rel_path);
    const Filesystem::PathSplitResult parent =
        Filesystem::fileSystemForTest().splitPathFromFilename(dst_file).value();
    TestEnvironment::createPath(std::string(parent.directory_));
    TestEnvironment::writeStringToFileForTest(dst_file,
                                              TestEnvironment::readFileToStringForTest(src_file),
                                              /*fully_qualified_path=*/true);
  }

  // Verify text value is treated as a binary blob regardless of source line-ending settings.
  TestEnvironment::writeStringToFileForTest(absl::StrCat(test_data, "/root/envoy/file_lf"),
                                            "hello\nworld");
  TestEnvironment::writeStringToFileForTest(absl::StrCat(test_data, "/root/envoy/file_crlf"),
                                            "hello\r\nworld");

  // Deliberate symlink of doom.
  const std::string loop_path = absl::StrCat(temp_dir, "/loop");
  TestEnvironment::createPath(loop_path);

  TestEnvironment::createSymlink(absl::StrCat(temp_dir, "/root"),
                                 absl::StrCat(temp_dir, "/current"));
  TestEnvironment::createSymlink(absl::StrCat(temp_dir, "/root/envoy/subdir"),
                                 absl::StrCat(temp_dir, "/root/envoy/badlink"));
  TestEnvironment::createSymlink(loop_path, absl::StrCat(loop_path, "/loop"));
}

class LoaderImplTest : public testing::Test {
protected:
  LoaderImplTest() : api_(Api::createApiForTest(store_)) { local_info_.node_.set_cluster(""); }

  virtual void setup() {
    EXPECT_CALL(dispatcher_, createFilesystemWatcher_()).WillRepeatedly([this] {
      Filesystem::MockWatcher* mock_watcher = new NiceMock<Filesystem::MockWatcher>();
      EXPECT_CALL(*mock_watcher, addWatch(_, Filesystem::Watcher::Events::MovedTo, _))
          .WillRepeatedly(
              [this](absl::string_view path, uint32_t, Filesystem::Watcher::OnChangedCb cb) {
                EXPECT_EQ(path, expected_watch_root_);
                on_changed_cbs_.emplace_back(cb);
                return absl::OkStatus();
              });
      return mock_watcher;
    });
  }

  Event::MockDispatcher dispatcher_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  Stats::TestUtil::TestStore store_;
  Random::MockRandomGenerator generator_;
  std::unique_ptr<LoaderImpl> loader_;
  Api::ApiPtr api_;
  Upstream::MockClusterManager cm_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  std::vector<Filesystem::Watcher::OnChangedCb> on_changed_cbs_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;
  std::string expected_watch_root_;
};

class DiskLoaderImplTest : public LoaderImplTest {
public:
  void SetUp() override { setupTestFilesystem(); }

  void TearDown() override {
    TestEnvironment::removePath(TestEnvironment::temporaryPath("test/common/runtime/test_data"));
  }

  void run(const std::string& primary_dir, const std::string& override_dir) {
    envoy::config::bootstrap::v3::Runtime runtime;
    runtime.mutable_base()->MergeFrom(base_);
    expected_watch_root_ = TestEnvironment::temporaryPath(primary_dir);
    runtime.set_symlink_root(expected_watch_root_);
    runtime.set_subdirectory("envoy");
    runtime.set_override_subdirectory(override_dir);

    envoy::config::bootstrap::v3::LayeredRuntime layered_runtime;
    Config::translateRuntime(runtime, layered_runtime);
    absl::StatusOr<std::unique_ptr<Runtime::LoaderImpl>> loader =
        Runtime::LoaderImpl::create(dispatcher_, tls_, layered_runtime, local_info_, store_,
                                    generator_, validation_visitor_, *api_);
    THROW_IF_NOT_OK_REF(loader.status());
    loader_ = std::move(loader.value());
  }

  void write(const std::string& path, const std::string& value) {
    TestEnvironment::writeStringToFileForTest(path, value);
  }

  void updateDiskLayer(uint32_t layer) {
    ASSERT_LT(layer, on_changed_cbs_.size());
    EXPECT_OK(on_changed_cbs_[layer](Filesystem::Watcher::Events::MovedTo));
  }

  Protobuf::Struct base_;
};

TEST_F(DiskLoaderImplTest, EmptyKeyTest) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");

  EXPECT_FALSE(loader_->snapshot().get("").has_value());
  EXPECT_EQ(11, loader_->snapshot().getInteger("", 11));
  EXPECT_EQ(1.1, loader_->snapshot().getDouble("", 1.1));
  EXPECT_EQ(false, loader_->snapshot().featureEnabled("", 0));
  EXPECT_EQ(true, loader_->snapshot().featureEnabled("", 100));
  EXPECT_EQ(true, loader_->snapshot().getBoolean("", true));
  EXPECT_EQ(false, loader_->snapshot().getBoolean("", false));
}

TEST_F(DiskLoaderImplTest, DoubleUintInteraction) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");

  EXPECT_EQ(2UL, loader_->snapshot().getInteger("file3", 1));
  EXPECT_EQ(2.0, loader_->snapshot().getDouble("file3", 1.1));
}

TEST_F(DiskLoaderImplTest, DoubleUintInteractionNegatives) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");

  EXPECT_EQ(1, loader_->snapshot().getInteger("file_with_negative_double", 1));
  EXPECT_EQ(-4.2, loader_->snapshot().getDouble("file_with_negative_double", 1.1));
}

TEST_F(DiskLoaderImplTest, All) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");

  // Basic string getting.
  EXPECT_EQ("world", loader_->snapshot().get("file2").value().get());
  EXPECT_EQ("hello", loader_->snapshot().get("subdir.file").value().get());
  EXPECT_EQ("hello\nworld", loader_->snapshot().get("file_lf").value().get());
  EXPECT_EQ("hello\r\nworld", loader_->snapshot().get("file_crlf").value().get());
  EXPECT_FALSE(loader_->snapshot().get("invalid").has_value());

  // Existence checking.
  EXPECT_EQ(true, loader_->snapshot().get("file2").has_value());
  EXPECT_EQ(true, loader_->snapshot().get("subdir.file").has_value());
  EXPECT_EQ(false, loader_->snapshot().get("invalid").has_value());

  // Integer getting.
  EXPECT_EQ(1UL, loader_->snapshot().getInteger("file1", 1));
  EXPECT_EQ(2UL, loader_->snapshot().getInteger("file3", 1));
  EXPECT_EQ(123UL, loader_->snapshot().getInteger("file4", 1));

  // Double getting.
  // Bogus string, expect default.
  EXPECT_EQ(42.1, loader_->snapshot().getDouble("file_with_words", 42.1));
  // Valid float string.
  EXPECT_EQ(23.2, loader_->snapshot().getDouble("file_with_double", 1.1));
  // Valid float string followed by newlines.
  EXPECT_EQ(3.141, loader_->snapshot().getDouble("file_with_double_newlines", 1.1));

  const auto snapshot = reinterpret_cast<const SnapshotImpl*>(&loader_->snapshot());

  // Validate that the layer name is set properly for static layers.
  EXPECT_EQ("base", snapshot->getLayers()[0]->name());
  EXPECT_EQ("root", snapshot->getLayers()[1]->name());
  EXPECT_EQ("override", snapshot->getLayers()[2]->name());
  EXPECT_EQ("admin", snapshot->getLayers()[3]->name());

  // Boolean getting.
  // Lower-case boolean specification.
  EXPECT_EQ(true, snapshot->getBoolean("file11", false));
  EXPECT_EQ(true, snapshot->getBoolean("file11", true));
  // Lower-case boolean specification with leading whitespace.
  EXPECT_EQ(true, snapshot->getBoolean("file13", true));
  EXPECT_EQ(true, snapshot->getBoolean("file13", false));
  // File1 is not a boolean. Should take default.
  EXPECT_EQ(true, snapshot->getBoolean("file1", true));
  EXPECT_EQ(false, snapshot->getBoolean("file1", false));

  // Feature defaults.
  // test_feature_true is explicitly set true in runtime_features.cc
  EXPECT_EQ(true, snapshot->runtimeFeatureEnabled("envoy.reloadable_features.test_feature_true"));
  // test_feature_false is not in runtime_features.cc and so is false by default.
  EXPECT_EQ(false, snapshot->runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));

  // Deprecation
  EXPECT_EQ(false, snapshot->deprecatedFeatureEnabled(
                       "envoy.deprecated_features.deprecated.proto:is_deprecated_fatal", false));

  // Feature defaults via helper function.
  EXPECT_EQ(false, runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));
  EXPECT_EQ(true, runtimeFeatureEnabled("envoy.reloadable_features.test_feature_true"));

  // Files with comments.
  EXPECT_EQ(123UL, loader_->snapshot().getInteger("file5", 1));
  EXPECT_EQ(2.718, loader_->snapshot().getDouble("file_with_double_comment", 1.1));
  EXPECT_EQ("/home#about-us", loader_->snapshot().get("file6").value().get());
  EXPECT_EQ("", loader_->snapshot().get("file7").value().get());

  // Feature enablement.
  EXPECT_CALL(generator_, random()).WillOnce(Return(1));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file3", 1));

  EXPECT_CALL(generator_, random()).WillOnce(Return(2));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file3", 1));

  // Fractional percent feature enablement
  envoy::type::v3::FractionalPercent fractional_percent;
  fractional_percent.set_numerator(5);
  fractional_percent.set_denominator(envoy::type::v3::FractionalPercent::TEN_THOUSAND);

  EXPECT_CALL(generator_, random()).WillOnce(Return(50));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file8", fractional_percent)); // valid data

  EXPECT_CALL(generator_, random()).WillOnce(Return(60));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file8", fractional_percent)); // valid data

  // We currently expect that runtime values represented as fractional percents that are provided as
  // integers are parsed simply as percents (denominator of 100).
  EXPECT_CALL(generator_, random()).WillOnce(Return(53));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file10", fractional_percent)); // valid int data
  EXPECT_CALL(generator_, random()).WillOnce(Return(51));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file10", fractional_percent)); // valid int data

  EXPECT_CALL(generator_, random()).WillOnce(Return(4));
  EXPECT_TRUE(
      loader_->snapshot().featureEnabled("file9", fractional_percent)); // invalid proto data

  EXPECT_CALL(generator_, random()).WillOnce(Return(6));
  EXPECT_FALSE(
      loader_->snapshot().featureEnabled("file9", fractional_percent)); // invalid proto data

  EXPECT_CALL(generator_, random()).WillOnce(Return(4));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file1", fractional_percent)); // invalid data

  EXPECT_CALL(generator_, random()).WillOnce(Return(6));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file1", fractional_percent)); // invalid data

  // Check stable value
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file3", 1, 1));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file3", 1, 3));

  // Check stable value and num buckets.
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file4", 1, 200, 300));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file4", 1, 122, 300));

  // Overrides from override dir
  EXPECT_EQ("hello override", loader_->snapshot().get("file1").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(24, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(4, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

TEST_F(DiskLoaderImplTest, UintLargeIntegerConversion) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");

  EXPECT_EQ(1, loader_->snapshot().getInteger("file_with_large_integer", 1));
}

TEST_F(DiskLoaderImplTest, GetLayers) {
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    foo: whatevs
  )EOF");
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");
  const auto& layers = loader_->snapshot().getLayers();
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(4, layers.size());
  EXPECT_EQ(4, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ("whatevs", layers[0]->values().find("foo")->second.raw_string_value_);
  EXPECT_EQ("hello", layers[1]->values().find("file1")->second.raw_string_value_);
  EXPECT_EQ("hello override", layers[2]->values().find("file1")->second.raw_string_value_);
  // Admin should be last
  EXPECT_NE(nullptr, dynamic_cast<const AdminLayer*>(layers.back().get()));
  EXPECT_TRUE(layers[3]->values().empty());

  ASSERT_OK(loader_->mergeValues({{"foo", "bar"}}));
  // The old snapshot and its layers should have been invalidated. Refetch.
  const auto& new_layers = loader_->snapshot().getLayers();
  EXPECT_EQ("bar", new_layers[3]->values().find("foo")->second.raw_string_value_);
  EXPECT_EQ(2, store_.counter("runtime.load_success").value());
}

TEST_F(DiskLoaderImplTest, UpdateCallbackRunsOnDiskLayerChange) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");
  MockFunction<void()> update_cb;
  Common::CallbackHandlePtr handle = loader_->addUpdateCallback(update_cb.AsStdFunction());

  EXPECT_CALL(update_cb, Call());
  updateDiskLayer(0);
}

TEST_F(DiskLoaderImplTest, BadDirectory) {
  setup();
  run("/baddir", "/baddir");
  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(0, store_.counter("runtime.override_dir_exists").value());
  EXPECT_EQ(1, store_.counter("runtime.override_dir_not_exists").value());
}

// Validate that an error in a layer will results in appropriate stats tracking.
TEST_F(DiskLoaderImplTest, DiskLayerFailure) {
  setup();
  // Symlink loopy configuration will result in an error.
  run("test/common/runtime/test_data", "loop");
  EXPECT_EQ(1, store_.counter("runtime.load_error").value());
  EXPECT_EQ(0, store_.counter("runtime.load_success").value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(0, store_.counter("runtime.override_dir_exists").value());
  EXPECT_EQ(1, store_.counter("runtime.override_dir_not_exists").value());
}

TEST_F(DiskLoaderImplTest, OverrideFolderDoesNotExist) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override_does_not_exist");

  EXPECT_EQ("hello", loader_->snapshot().get("file1").value().get());
  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(0, store_.counter("runtime.override_dir_exists").value());
  EXPECT_EQ(1, store_.counter("runtime.override_dir_not_exists").value());
}

TEST_F(DiskLoaderImplTest, FileDoesNotExist) {
  EXPECT_CALL(dispatcher_, createFilesystemWatcher_()).WillRepeatedly([] {
    Filesystem::MockWatcher* mock_watcher = new NiceMock<Filesystem::MockWatcher>();
    EXPECT_CALL(*mock_watcher, addWatch(_, Filesystem::Watcher::Events::MovedTo, _))
        .WillRepeatedly(Return(absl::InvalidArgumentError("file does not exist")));
    return mock_watcher;
  });

  EXPECT_THROW_WITH_MESSAGE(
      run("test/common/runtime/test_data/current", "envoy_override_does_not_exist"), EnvoyException,
      "file does not exist");
}

TEST_F(DiskLoaderImplTest, PercentHandling) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");

  envoy::type::v3::FractionalPercent default_value;

  // Smoke test integer value of 0, should be interpreted as 0%
  {
    ASSERT_OK(loader_->mergeValues({{"foo", "0"}}));

    EXPECT_FALSE(loader_->snapshot().featureEnabled("foo", default_value, 0));
    EXPECT_FALSE(loader_->snapshot().featureEnabled("foo", default_value, 5));
  }

  // Smoke test integer value of 5, should be interpreted as 5%
  {
    ASSERT_OK(loader_->mergeValues({{"foo", "5"}}));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 0));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 4));
    EXPECT_FALSE(loader_->snapshot().featureEnabled("foo", default_value, 5));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 100));
  }

  // Verify uint64 -> uint32 conversion by using a runtime value with all 0s in
  // the bottom 32 bits. If it were to be naively treated as a uint32_t then it
  // would appear as 0%, but it should be 100% because we assume the
  // denominator is 100
  {
    // NOTE: high_value has to have the property that the lowest 32 bits % 100
    // is less than 100. If it's greater than 100 the test will pass whether or
    // not the uint32 conversion is handled properly.
    uint64_t high_value = 1ULL << 60;
    std::string high_value_str = std::to_string(high_value);
    ASSERT_OK(loader_->mergeValues({{"foo", high_value_str}}));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 0));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 50));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 100));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 12389));
    EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", default_value, 23859235));
  }
}

void testNewOverrides(Loader& loader, Stats::TestUtil::TestStore& store) {
  Stats::Gauge& admin_overrides_active =
      store.gauge("runtime.admin_overrides_active", Stats::Gauge::ImportMode::NeverImport);

  // New string.
  ASSERT_OK(loader.mergeValues({{"foo", "bar"}}));
  EXPECT_EQ("bar", loader.snapshot().get("foo").value().get());
  EXPECT_EQ(1, admin_overrides_active.value());

  // Remove new string.
  ASSERT_OK(loader.mergeValues({{"foo", ""}}));
  EXPECT_FALSE(loader.snapshot().get("foo").has_value());
  EXPECT_EQ(0, admin_overrides_active.value());

  // New integer.
  ASSERT_OK(loader.mergeValues({{"baz", "42"}}));
  EXPECT_EQ(42, loader.snapshot().getInteger("baz", 0));
  EXPECT_EQ(1, admin_overrides_active.value());

  // Remove new integer.
  ASSERT_OK(loader.mergeValues({{"baz", ""}}));
  EXPECT_EQ(0, loader.snapshot().getInteger("baz", 0));
  EXPECT_EQ(0, admin_overrides_active.value());

  // New double.
  ASSERT_OK(loader.mergeValues({{"beep", "42.1"}}));
  EXPECT_EQ(42.1, loader.snapshot().getDouble("beep", 1.2));
  EXPECT_EQ(1, admin_overrides_active.value());

  // Remove new double.
  ASSERT_OK(loader.mergeValues({{"beep", ""}}));
  EXPECT_EQ(1.2, loader.snapshot().getDouble("beep", 1.2));
  EXPECT_EQ(0, admin_overrides_active.value());
}

TEST_F(DiskLoaderImplTest, MergeValues) {
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");
  testNewOverrides(*loader_, store_);
  Stats::Gauge& admin_overrides_active =
      store_.gauge("runtime.admin_overrides_active", Stats::Gauge::ImportMode::NeverImport);

  // Override string
  ASSERT_OK(loader_->mergeValues({{"file2", "new world"}}));
  EXPECT_EQ("new world", loader_->snapshot().get("file2").value().get());
  EXPECT_EQ(1, admin_overrides_active.value());

  // Remove overridden string
  ASSERT_OK(loader_->mergeValues({{"file2", ""}}));
  EXPECT_EQ("world", loader_->snapshot().get("file2").value().get());
  EXPECT_EQ(0, admin_overrides_active.value());

  // Override integer
  ASSERT_OK(loader_->mergeValues({{"file3", "42"}}));
  EXPECT_EQ(42, loader_->snapshot().getInteger("file3", 1));
  EXPECT_EQ(1, admin_overrides_active.value());

  // Remove overridden integer
  ASSERT_OK(loader_->mergeValues({{"file3", ""}}));
  EXPECT_EQ(2, loader_->snapshot().getInteger("file3", 1));
  EXPECT_EQ(0, admin_overrides_active.value());

  // Override double
  ASSERT_OK(loader_->mergeValues({{"file_with_double", "42.1"}}));
  EXPECT_EQ(42.1, loader_->snapshot().getDouble("file_with_double", 1.1));
  EXPECT_EQ(1, admin_overrides_active.value());

  // Remove overridden double
  ASSERT_OK(loader_->mergeValues({{"file_with_double", ""}}));
  EXPECT_EQ(23.2, loader_->snapshot().getDouble("file_with_double", 1.1));
  EXPECT_EQ(0, admin_overrides_active.value());

  // Override override string
  ASSERT_OK(loader_->mergeValues({{"file1", "hello overridden override"}}));
  EXPECT_EQ("hello overridden override", loader_->snapshot().get("file1").value().get());
  EXPECT_EQ(1, admin_overrides_active.value());

  // Remove overridden override string
  ASSERT_OK(loader_->mergeValues({{"file1", ""}}));
  EXPECT_EQ("hello override", loader_->snapshot().get("file1").value().get());
  EXPECT_EQ(0, admin_overrides_active.value());
  EXPECT_EQ(0, store_.gauge("runtime.admin_overrides_active", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  EXPECT_EQ(15, store_.counter("runtime.load_success").value());
  EXPECT_EQ(4, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

// Validate that admin overrides disk, disk overrides bootstrap.
TEST_F(DiskLoaderImplTest, LayersOverride) {
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    some: thing
    other: thang
    file2: whatevs
  )EOF");
  setup();
  run("test/common/runtime/test_data/current", "envoy_override");
  // Disk overrides bootstrap.
  EXPECT_EQ("world", loader_->snapshot().get("file2").value().get());
  EXPECT_EQ("thing", loader_->snapshot().get("some").value().get());
  EXPECT_EQ("thang", loader_->snapshot().get("other").value().get());
  // Admin overrides disk and bootstrap.
  ASSERT_OK(loader_->mergeValues({{"file2", "pluto"}, {"some", "day soon"}}));
  EXPECT_EQ("pluto", loader_->snapshot().get("file2").value().get());
  EXPECT_EQ("day soon", loader_->snapshot().get("some").value().get());
  EXPECT_EQ("thang", loader_->snapshot().get("other").value().get());
  // Admin overrides stick over filesystem updates.
  EXPECT_EQ("Layer cake", loader_->snapshot().get("file14").value().get());
  EXPECT_EQ("Cheese cake", loader_->snapshot().get("file15").value().get());
  ASSERT_OK(loader_->mergeValues({{"file14", "Mega layer cake"}}));
  EXPECT_EQ("Mega layer cake", loader_->snapshot().get("file14").value().get());
  EXPECT_EQ("Cheese cake", loader_->snapshot().get("file15").value().get());
  write("test/common/runtime/test_data/current/envoy/file14", "Sad cake");
  write("test/common/runtime/test_data/current/envoy/file15", "Happy cake");
  updateDiskLayer(0);
  EXPECT_EQ("Mega layer cake", loader_->snapshot().get("file14").value().get());
  EXPECT_EQ("Happy cake", loader_->snapshot().get("file15").value().get());
}

TEST_F(DiskLoaderImplTest, FrozenRestartFeatureLayerLoadError) {
  const std::string dir = "test/common/runtime/test_data/current/envoy";
  setup();
  write(dir + "/envoy.restart_features.test_feature", "true");
  run("test/common/runtime/test_data/current", "envoy_override");
  loader_->freezeRestartFeatures();

  // The loop is a relative symlink so that each level of it costs the kernel a single symlink
  // to resolve. With an absolute target each level also resolves every symlink in the temporary
  // path again, and the kernel's limit of 40 can then be hit before the walk's depth limit. The
  // directory iterator skips entries that fail to stat, so the load would succeed.
  TestEnvironment::createSymlink(".", TestEnvironment::temporaryPath(dir + "/loop"));
  EXPECT_LOG_CONTAINS("error", "ignoring removal of envoy.restart_features.test_feature",
                      updateDiskLayer(0));
  EXPECT_EQ(1, store_.counter("runtime.load_error").value());
  EXPECT_TRUE(Runtime::runtimeFeatureEnabled("envoy.restart_features.test_feature"));
  EXPECT_EQ(1, store_.counter("runtime.restart_feature_ignored").value());
}

// Validate that multiple admin layers leads to a configuration load failure.
TEST_F(DiskLoaderImplTest, MultipleAdminLayersFail) {
  setup();
  envoy::config::bootstrap::v3::LayeredRuntime layered_runtime;
  {
    auto* layer = layered_runtime.add_layers();
    layer->set_name("admin_0");
    layer->mutable_admin_layer();
  }
  {
    auto* layer = layered_runtime.add_layers();
    layer->set_name("admin_1");
    layer->mutable_admin_layer();
  }
  absl::StatusOr<std::unique_ptr<Runtime::LoaderImpl>> loader =
      Runtime::LoaderImpl::create(dispatcher_, tls_, layered_runtime, local_info_, store_,
                                  generator_, validation_visitor_, *api_);
  EXPECT_EQ(loader.status().message(),
            "Too many admin layers specified in LayeredRuntime, at most one may be specified");
}

TEST_F(DiskLoaderImplTest, ReservedLayerNameFails) {
  setup();
  envoy::config::bootstrap::v3::LayeredRuntime layered_runtime;
  auto* layer = layered_runtime.add_layers();
  layer->set_name("frozen_restart_features");
  layer->mutable_admin_layer();
  absl::StatusOr<std::unique_ptr<Runtime::LoaderImpl>> loader =
      Runtime::LoaderImpl::create(dispatcher_, tls_, layered_runtime, local_info_, store_,
                                  generator_, validation_visitor_, *api_);
  EXPECT_EQ(loader.status().message(), "Reserved layer name: frozen_restart_features");
}

class StaticLoaderImplTest : public LoaderImplTest {
protected:
  void setup() override {
    LoaderImplTest::setup();
    envoy::config::bootstrap::v3::LayeredRuntime layered_runtime;
    {
      auto* layer = layered_runtime.add_layers();
      layer->set_name("base");
      layer->mutable_static_layer()->MergeFrom(base_);
    }
    {
      auto* layer = layered_runtime.add_layers();
      layer->set_name("admin");
      layer->mutable_admin_layer();
    }
    absl::StatusOr<std::unique_ptr<Runtime::LoaderImpl>> loader =
        Runtime::LoaderImpl::create(dispatcher_, tls_, layered_runtime, local_info_, store_,
                                    generator_, validation_visitor_, *api_);
    THROW_IF_NOT_OK_REF(loader.status());
    loader_ = std::move(loader.value());
  }

  Protobuf::Struct base_;
};

TEST_F(StaticLoaderImplTest, All) {
  setup();
  EXPECT_FALSE(loader_->snapshot().get("foo").has_value());
  EXPECT_EQ(1UL, loader_->snapshot().getInteger("foo", 1));
  EXPECT_EQ(1.1, loader_->snapshot().getDouble("foo", 1.1));
  EXPECT_CALL(generator_, random()).WillOnce(Return(49));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("foo", 50));
  testNewOverrides(*loader_, store_);
}

#ifdef ENVOY_ENABLE_QUIC
TEST_F(StaticLoaderImplTest, QuicheReloadableFlags) {
  EXPECT_TRUE(GetQuicheReloadableFlag(quic_testonly_default_true));
  EXPECT_FALSE(GetQuicheReloadableFlag(quic_testonly_default_false));

  SetQuicheReloadableFlag(quic_testonly_default_true, false);

  EXPECT_FALSE(GetQuicheReloadableFlag(quic_testonly_default_true));
  EXPECT_FALSE(GetQuicheReloadableFlag(quic_testonly_default_false));

  // Test that Quiche flags can be overwritten via Envoy runtime config.
  base_ = TestUtility::parseYaml<Protobuf::Struct>(
      "envoy.reloadable_features.FLAGS_envoy_quiche_reloadable_flag_quic_testonly_default_true: "
      "true");
  setup();

  EXPECT_TRUE(GetQuicheReloadableFlag(quic_testonly_default_true));
  EXPECT_FALSE(GetQuicheReloadableFlag(quic_testonly_default_false));

  // Test that Quiche flags can be overwritten again.
  base_ = TestUtility::parseYaml<Protobuf::Struct>(
      "envoy.reloadable_features.FLAGS_envoy_quiche_reloadable_flag_quic_testonly_default_true: "
      "false");
  setup();

  EXPECT_FALSE(GetQuicheReloadableFlag(quic_testonly_default_true));
  EXPECT_FALSE(GetQuicheReloadableFlag(quic_testonly_default_false));
}
#endif

TEST_F(StaticLoaderImplTest, RemovedFlags) {
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    envoy.reloadable_features.removed_foo: true
  )EOF");
  EXPECT_ENVOY_BUG(setup(), "envoy.reloadable_features.removed_foo");
}

TEST_F(StaticLoaderImplTest, FrozenRestartFeaturesRejectAdminChanges) {
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    envoy.restart_features.test_feature: true
  )EOF");
  setup();
  loader_->freezeRestartFeatures();

  EXPECT_THAT(loader_->mergeValues({{"envoy.restart_features.test_feature", "false"}}),
              StatusHelpers::HasStatusCode(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(loader_->mergeValues({{"envoy.restart_features.test_feature", ""}}),
              StatusHelpers::HasStatusCode(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(
      loader_->mergeValues({{"foo", "bar"}, {"envoy.restart_features.test_feature", "false"}}),
      StatusHelpers::HasStatusCode(absl::StatusCode::kFailedPrecondition));
  EXPECT_FALSE(loader_->snapshot().get("foo").has_value());
  EXPECT_TRUE(Runtime::runtimeFeatureEnabled("envoy.restart_features.test_feature"));
}

TEST_F(StaticLoaderImplTest, ProtoParsingInvalidField) {
  base_ = TestUtility::parseYaml<Protobuf::Struct>("file0:");
  EXPECT_THROW_WITH_MESSAGE(setup(), EnvoyException, "Invalid runtime entry value for file0");
}

TEST_F(StaticLoaderImplTest, ProtoParsing) {
  // Validate proto parsing sanity.
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    file1: hello override
    file2: world
    file3: 2
    file4: 123
    file8:
      numerator: 52
      denominator: HUNDRED
    file80:
      numerator: 52
      denominator: TEN_THOUSAND
    file800:
      numerator: 52
      denominator: MILLION
    file9:
      numerator: 100
      denominator: NONSENSE
    file10: 52
    file11: true
    file13: false
    subdir:
      file: "hello"
    numerator_only:
      numerator: 52
    denominator_only:
      denominator: HUNDRED
    false_friend:
      numerator: 100
      foo: bar
    empty: {}
    file_with_words: "some words"
    file_with_double: 23.2
    file_lf: "hello\nworld"
    file_crlf: "hello\r\nworld"
    bool_as_int0: 0
    bool_as_int1: 1
  )EOF");
  setup();

  // Basic string getting.
  EXPECT_EQ("world", loader_->snapshot().get("file2").value().get());
  EXPECT_EQ("hello", loader_->snapshot().get("subdir.file").value().get());
  EXPECT_EQ("hello\nworld", loader_->snapshot().get("file_lf").value().get());
  EXPECT_EQ("hello\r\nworld", loader_->snapshot().get("file_crlf").value().get());
  EXPECT_FALSE(loader_->snapshot().get("invalid").has_value());

  // Integer getting.
  EXPECT_EQ(1UL, loader_->snapshot().getInteger("file1", 1));
  EXPECT_EQ(2UL, loader_->snapshot().getInteger("file3", 1));
  EXPECT_EQ(123UL, loader_->snapshot().getInteger("file4", 1));

  // Double getting.
  EXPECT_EQ(1.1, loader_->snapshot().getDouble("file_with_words", 1.1));
  EXPECT_EQ(23.2, loader_->snapshot().getDouble("file_with_double", 1.1));
  EXPECT_EQ(2.0, loader_->snapshot().getDouble("file3", 3.3));

  // Boolean getting.
  const auto snapshot = reinterpret_cast<const SnapshotImpl*>(&loader_->snapshot());

  EXPECT_EQ(true, snapshot->getBoolean("file11", true));
  EXPECT_EQ(true, snapshot->getBoolean("file11", false));

  EXPECT_EQ(false, snapshot->getBoolean("file13", true));
  EXPECT_EQ(false, snapshot->getBoolean("file13", false));

  EXPECT_EQ(0, snapshot->getInteger("bool_as_int0", 333));
  EXPECT_EQ(1, snapshot->getInteger("bool_as_int1", 333));

  EXPECT_EQ(false, snapshot->getBoolean("bool_as_int0", true));
  EXPECT_EQ(false, snapshot->getBoolean("bool_as_int0", false));
  EXPECT_EQ(true, snapshot->getBoolean("bool_as_int1", false));
  EXPECT_EQ(true, snapshot->getBoolean("bool_as_int1", true));
  EXPECT_EQ(true, snapshot->getBoolean("file11", false));
  EXPECT_EQ(true, snapshot->getBoolean("file11", true));

  // Test that a double value is not parsed as a boolean even though integers are fine.
  EXPECT_EQ(true, snapshot->getBoolean("file_with_double", true));
  EXPECT_EQ(false, snapshot->getBoolean("file_with_double", false));

  // Not a boolean. Expect the default.
  EXPECT_EQ(true, snapshot->getBoolean("file1", true));
  EXPECT_EQ(false, snapshot->getBoolean("file1", false));
  EXPECT_EQ(true, snapshot->getBoolean("blah.blah", true));
  EXPECT_EQ(false, snapshot->getBoolean("blah.blah", false));

  // Fractional percent feature enablement
  envoy::type::v3::FractionalPercent fractional_percent;
  fractional_percent.set_numerator(5);
  fractional_percent.set_denominator(envoy::type::v3::FractionalPercent::MILLION);

  EXPECT_CALL(generator_, random()).WillOnce(Return(50));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file8", fractional_percent)); // valid data
  EXPECT_CALL(generator_, random()).WillOnce(Return(50));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file80", fractional_percent)); // valid data
  EXPECT_CALL(generator_, random()).WillOnce(Return(50));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file800", fractional_percent)); // valid data
  EXPECT_CALL(generator_, random()).WillOnce(Return(60));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file8", fractional_percent)); // valid data

  // We currently expect that runtime values represented as fractional percents that are provided as
  // integers are parsed simply as percents (denominator of 100).
  EXPECT_CALL(generator_, random()).WillOnce(Return(53));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("file10", fractional_percent)); // valid int data
  EXPECT_CALL(generator_, random()).WillOnce(Return(51));
  EXPECT_TRUE(loader_->snapshot().featureEnabled("file10", fractional_percent)); // valid int data

  // Invalid fractional percent is ignored.
  EXPECT_CALL(generator_, random()).WillOnce(Return(4));
  EXPECT_TRUE(
      loader_->snapshot().featureEnabled("file9", fractional_percent)); // invalid proto data
  EXPECT_CALL(generator_, random()).WillOnce(Return(6));
  EXPECT_FALSE(
      loader_->snapshot().featureEnabled("file9", fractional_percent)); // invalid proto data
  EXPECT_CALL(generator_, random()).WillOnce(Return(4));
  EXPECT_TRUE(
      loader_->snapshot().featureEnabled("false_friend", fractional_percent)); // invalid proto data
  EXPECT_CALL(generator_, random()).WillOnce(Return(6));
  EXPECT_FALSE(
      loader_->snapshot().featureEnabled("false_friend", fractional_percent)); // invalid proto data

  // Numerator only FractionalPercent is handled.
  EXPECT_CALL(generator_, random()).WillOnce(Return(50));
  EXPECT_TRUE(
      loader_->snapshot().featureEnabled("numerator_only", fractional_percent)); // valid data
  EXPECT_CALL(generator_, random()).WillOnce(Return(60));
  EXPECT_FALSE(
      loader_->snapshot().featureEnabled("numerator_only", fractional_percent)); // valid data

  // Denominator only FractionalPercent is handled.
  EXPECT_CALL(generator_, random()).WillOnce(Return(4));
  EXPECT_FALSE(
      loader_->snapshot().featureEnabled("denominator_only", fractional_percent)); // valid data
  EXPECT_CALL(generator_, random()).WillOnce(Return(6));
  EXPECT_FALSE(
      loader_->snapshot().featureEnabled("denominator_only", fractional_percent)); // valid data

  // Empty message is handled.
  EXPECT_CALL(generator_, random()).WillOnce(Return(4));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("empty", fractional_percent)); // valid data
  EXPECT_CALL(generator_, random()).WillOnce(Return(6));
  EXPECT_FALSE(loader_->snapshot().featureEnabled("empty", fractional_percent)); // valid data

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(22, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());

  // While null values are generally filtered out by walkProtoValue, test manually.
  Protobuf::Value empty_value;
  const_cast<SnapshotImpl&>(dynamic_cast<const SnapshotImpl&>(loader_->snapshot()))
      .createEntry(empty_value, "");
}

// Test that an ENVOY_BUG is emitted for a value with `envoy.reloadable_features` as a prefix which
// isn't an actual feature flag.
TEST_F(StaticLoaderImplTest, ProtoParsingRuntimeFeaturePrefix) {
  // Validate proto parsing sanity.
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    envoy.reloadable_features.not_a_feature: true
  )EOF");
  EXPECT_ENVOY_BUG(setup(),
                   "Using a removed guard envoy.reloadable_features.not_a_feature. In future "
                   "version of Envoy this will be treated as invalid configuration");
}

// Test that legacy names do not result in an ENVOY_BUG and the values can be fetched correctly.
// Success for this test relies on no ENVOY_BUG triggering, which means this would only fail
// in a debug build if the bug was present.
TEST_F(StaticLoaderImplTest, ProtoParsingRuntimeFeaturePrefixLegacy) {
  // Validate proto parsing sanity.
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    envoy.reloadable_features.max_request_headers_count: 2
    envoy.reloadable_features.max_response_headers_count: 3
    envoy.reloadable_features.max_request_headers_size_kb: 4
    envoy.reloadable_features.max_response_headers_size_kb: 5
  )EOF");
  setup();

  EXPECT_EQ(2, loader_->snapshot().getInteger(Http::MaxRequestHeadersCountOverrideKey, 0));
  EXPECT_EQ(3, loader_->snapshot().getInteger(Http::MaxResponseHeadersCountOverrideKey, 0));
  EXPECT_EQ(4, loader_->snapshot().getInteger(Http::MaxRequestHeadersSizeOverrideKey, 0));
  EXPECT_EQ(5, loader_->snapshot().getInteger(Http::MaxResponseHeadersSizeOverrideKey, 0));
}

TEST_F(StaticLoaderImplTest, InvalidNumerator) {
  base_ = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    invalid_numerator:
      numerator: 111
      denominator: HUNDRED
  )EOF");
  setup();

  envoy::type::v3::FractionalPercent fractional_percent;

  // There is no assertion here - when numerator is invalid
  // featureEnabled() will just drop debug log line.
  EXPECT_CALL(generator_, random()).WillOnce(Return(500000));
  EXPECT_LOG_CONTAINS("debug",
                      "runtime key 'invalid_numerator': numerator (111) > denominator (100), "
                      "condition always evaluates to true",
                      loader_->snapshot().featureEnabled("invalid_numerator", fractional_percent));
}

TEST_F(StaticLoaderImplTest, RuntimeFromNonWorkerThreads) {
  // Force the thread to be considered a non-worker thread.
  tls_.registered_ = false;
  setup();

  // Set up foo -> bar
  ASSERT_OK(loader_->mergeValues({{"foo", "bar"}}));
  EXPECT_EQ("bar", loader_->threadsafeSnapshot()->get("foo").value().get());
  const Snapshot* original_snapshot_pointer = loader_->threadsafeSnapshot().get();

  // Now set up a test thread which verifies foo -> bar
  //
  // Then change foo and make sure the test thread picks up the change.
  bool read_bar = false;
  bool updated_eep = false;
  Thread::MutexBasicLockable mutex;
  Thread::CondVar foo_read;
  Thread::CondVar foo_changed;
  const Snapshot* original_thread_snapshot_pointer = nullptr;
  auto thread = Thread::threadFactoryForTest().createThread([&]() {
    {
      Thread::LockGuard lock(mutex);
      EXPECT_EQ("bar", loader_->threadsafeSnapshot()->get("foo").value().get());
      read_bar = true;
      original_thread_snapshot_pointer = loader_->threadsafeSnapshot().get();
      EXPECT_EQ(original_thread_snapshot_pointer, loader_->threadsafeSnapshot().get());
      foo_read.notifyOne();
    }

    {
      Thread::LockGuard lock(mutex);
      if (!updated_eep) {
        foo_changed.wait(mutex);
      }
      EXPECT_EQ("eep", loader_->threadsafeSnapshot()->get("foo").value().get());
    }
  });

  {
    Thread::LockGuard lock(mutex);
    if (!read_bar) {
      foo_read.wait(mutex);
    }
    ASSERT_OK(loader_->mergeValues({{"foo", "eep"}}));
    updated_eep = true;
  }

  {
    Thread::LockGuard lock(mutex);
    foo_changed.notifyOne();
    EXPECT_EQ("eep", loader_->threadsafeSnapshot()->get("foo").value().get());
  }

  thread->join();
  EXPECT_EQ(original_thread_snapshot_pointer, original_snapshot_pointer);
}

// Update callbacks run after every loaded snapshot, including one with no change, and observe the
// new snapshot from both snapshot() and threadsafeSnapshot().
TEST_F(StaticLoaderImplTest, UpdateCallbackObservesNewSnapshot) {
  setup();
  std::vector<std::string> observed;
  Common::CallbackHandlePtr handle = loader_->addUpdateCallback([&]() {
    const auto value = loader_->snapshot().get("foo");
    const auto threadsafe_value = loader_->threadsafeSnapshot()->get("foo");
    ASSERT_EQ(value.has_value(), threadsafe_value.has_value());
    if (value.has_value()) {
      EXPECT_EQ(value.ref(), threadsafe_value.ref());
    }
    observed.push_back(value.has_value() ? value.ref() : "<unset>");
  });
  EXPECT_TRUE(observed.empty());

  ASSERT_OK(loader_->mergeValues({{"foo", "bar"}}));
  ASSERT_OK(loader_->mergeValues({{"foo", ""}}));
  ASSERT_OK(loader_->onWorkerThreadsRegistered());
  EXPECT_THAT(observed, ElementsAre("bar", "<unset>", "<unset>"));
}

// A callback stops running once its handle is destroyed, and a handle can outlive the loader.
TEST_F(StaticLoaderImplTest, UpdateCallbackRemovedWithItsHandle) {
  setup();
  MockFunction<void()> first_cb;
  MockFunction<void()> second_cb;
  Common::CallbackHandlePtr first_handle = loader_->addUpdateCallback(first_cb.AsStdFunction());
  Common::CallbackHandlePtr second_handle = loader_->addUpdateCallback(second_cb.AsStdFunction());

  EXPECT_CALL(first_cb, Call());
  EXPECT_CALL(second_cb, Call()).Times(2);
  ASSERT_OK(loader_->mergeValues({{"foo", "bar"}}));
  first_handle.reset();
  ASSERT_OK(loader_->mergeValues({{"foo", "baz"}}));

  loader_.reset();
  second_handle.reset();
}

class DiskLayerTest : public testing::Test {
protected:
  DiskLayerTest() : api_(Api::createApiForTest()) {}

  static void SetUpTestSuite() { // NOLINT(readability-identifier-naming)
    setupTestFilesystem();
  }

  static void TearDownTestSuite() {
    TestEnvironment::removePath(TestEnvironment::temporaryPath("test/common/runtime/test_data"));
  }

  Api::ApiPtr api_;
};

TEST_F(DiskLayerTest, IllegalPath) {
  absl::Status creation_status;
#ifdef WIN32
  DiskLayer layer("test", R"EOF(\\.\)EOF", *api_, creation_status);
  EXPECT_EQ(creation_status.message(), R"EOF(Invalid path: \\.\)EOF");
#else
  DiskLayer layer("test", "/dev", *api_, creation_status);
  EXPECT_EQ(creation_status.message(), "Invalid path: /dev");
#endif
}

// Validate that we catch recursion that goes too deep in the runtime filesystem
// walk.
TEST_F(DiskLayerTest, Loop) {
  absl::Status creation_status;
  DiskLayer layer("test", TestEnvironment::temporaryPath("test/common/runtime/test_data/loop"),
                  *api_, creation_status);
  EXPECT_EQ(creation_status.message(), "Walk recursion depth exceeded 16");
}

TEST(NoRuntime, FeatureEnabled) {
  // Feature defaults work with no runtime setup.
  EXPECT_EQ(false, runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));
  EXPECT_EQ(true, runtimeFeatureEnabled("envoy.reloadable_features.test_feature_true"));
}

TEST(NoRuntime, DefaultIntValues) {
  // Feature defaults work with no runtime setup.
  EXPECT_ENVOY_BUG(
      EXPECT_EQ(0x1230000ABCDULL,
                getInteger("envoy.reloadable_features.test_int_feature_default", 0x1230000ABCDULL)),
      "requested an unsupported integer");
}

TEST(ExtensibleRuntimeTest, DefaultFallbackWithoutProvider) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_EQ(nullptr, ExtensibleRuntime::ProviderSingleton::getExisting());

  EXPECT_FALSE(
      ExtensibleRuntime::runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));
  EXPECT_TRUE(
      ExtensibleRuntime::runtimeFeatureEnabled("envoy.reloadable_features.test_feature_true"));

  EXPECT_FALSE(ExtensibleRuntime::connectionRuntimeFeatureEnabled(
      "envoy.reloadable_features.test_feature_false", stream_info));
  EXPECT_TRUE(ExtensibleRuntime::connectionRuntimeFeatureEnabled(
      "envoy.reloadable_features.test_feature_true", stream_info));

  EXPECT_FALSE(ExtensibleRuntime::requestRuntimeFeatureEnabled(
      "envoy.reloadable_features.test_feature_false", stream_info));
  EXPECT_TRUE(ExtensibleRuntime::requestRuntimeFeatureEnabled(
      "envoy.reloadable_features.test_feature_true", stream_info));

  EXPECT_FALSE(
      ExtensibleRuntime::runtimeFeatureEnabled(FLAGS_envoy_reloadable_features_test_feature_false,
                                               "envoy.reloadable_features.test_feature_false"));
  EXPECT_TRUE(
      ExtensibleRuntime::runtimeFeatureEnabled(FLAGS_envoy_reloadable_features_test_feature_true,
                                               "envoy.reloadable_features.test_feature_true"));

  EXPECT_FALSE(ExtensibleRuntime::connectionRuntimeFeatureEnabled(
      FLAGS_envoy_reloadable_features_test_feature_false,
      "envoy.reloadable_features.test_feature_false", stream_info));
  EXPECT_TRUE(ExtensibleRuntime::connectionRuntimeFeatureEnabled(
      FLAGS_envoy_reloadable_features_test_feature_true,
      "envoy.reloadable_features.test_feature_true", stream_info));

  EXPECT_FALSE(ExtensibleRuntime::requestRuntimeFeatureEnabled(
      FLAGS_envoy_reloadable_features_test_feature_false,
      "envoy.reloadable_features.test_feature_false", stream_info));
  EXPECT_TRUE(ExtensibleRuntime::requestRuntimeFeatureEnabled(
      FLAGS_envoy_reloadable_features_test_feature_true,
      "envoy.reloadable_features.test_feature_true", stream_info));
}

TEST(ExtensibleRuntimeTest, EvaluatesWithRegisteredProvider) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto provider = std::make_unique<NiceMock<ExtensibleRuntime::MockProvider>>();
  ExtensibleRuntime::MockProvider* provider_ptr = provider.get();
  ScopedInjectableLoader<ExtensibleRuntime::Provider> scoped_provider(std::move(provider));

  EXPECT_CALL(*provider_ptr, runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"))
      .WillOnce(Return(true));
  EXPECT_TRUE(
      ExtensibleRuntime::runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));

  EXPECT_CALL(*provider_ptr, connectionRuntimeFeatureEnabled(
                                 "envoy.reloadable_features.test_feature_false", Ref(stream_info)))
      .WillOnce(Return(true));
  EXPECT_TRUE(ExtensibleRuntime::connectionRuntimeFeatureEnabled(
      "envoy.reloadable_features.test_feature_false", stream_info));

  EXPECT_CALL(*provider_ptr, requestRuntimeFeatureEnabled(
                                 "envoy.reloadable_features.test_feature_true", Ref(stream_info)))
      .WillOnce(Return(false));
  EXPECT_FALSE(ExtensibleRuntime::requestRuntimeFeatureEnabled(
      "envoy.reloadable_features.test_feature_true", stream_info));

  EXPECT_CALL(*provider_ptr, runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"))
      .WillOnce(Return(true));
  EXPECT_TRUE(
      ExtensibleRuntime::runtimeFeatureEnabled(FLAGS_envoy_reloadable_features_test_feature_false,
                                               "envoy.reloadable_features.test_feature_false"));

  EXPECT_CALL(*provider_ptr, connectionRuntimeFeatureEnabled(
                                 "envoy.reloadable_features.test_feature_false", Ref(stream_info)))
      .WillOnce(Return(true));
  EXPECT_TRUE(ExtensibleRuntime::connectionRuntimeFeatureEnabled(
      FLAGS_envoy_reloadable_features_test_feature_false,
      "envoy.reloadable_features.test_feature_false", stream_info));

  EXPECT_CALL(*provider_ptr, requestRuntimeFeatureEnabled(
                                 "envoy.reloadable_features.test_feature_true", Ref(stream_info)))
      .WillOnce(Return(false));
  EXPECT_FALSE(ExtensibleRuntime::requestRuntimeFeatureEnabled(
      FLAGS_envoy_reloadable_features_test_feature_true,
      "envoy.reloadable_features.test_feature_true", stream_info));
}

TEST(ExtensibleRuntimeTest, NotifiesRegisteredProvider) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  NiceMock<Network::MockConnectionSocket> socket;
  Http::TestRequestHeaderMapImpl request_headers{{":path", "/"}};
  auto provider = std::make_unique<NiceMock<ExtensibleRuntime::MockProvider>>();
  ExtensibleRuntime::MockProvider* provider_ptr = provider.get();
  ScopedInjectableLoader<ExtensibleRuntime::Provider> scoped_provider(std::move(provider));

  EXPECT_CALL(*provider_ptr, onConnectionAccepted(Ref(socket), Ref(stream_info)));
  ExtensibleRuntime::onConnectionAccepted(socket, stream_info);

  EXPECT_CALL(*provider_ptr, onRequestHeaders(Ref(request_headers), Ref(stream_info)));
  ExtensibleRuntime::onRequestHeaders(request_headers, stream_info);
}

// Test RTDS layer(s).
class RtdsLoaderImplTest : public LoaderImplTest {
public:
  void setup() override {
    LoaderImplTest::setup();

    envoy::config::bootstrap::v3::LayeredRuntime config;
    *config.add_layers()->mutable_static_layer() = TestUtility::parseYaml<Protobuf::Struct>(R"EOF(
    foo: whatevs
    bar: yar
  )EOF");
    for (const auto& layer_resource_name : layers_) {
      auto* layer = config.add_layers();
      layer->set_name(layer_resource_name);
      auto* rtds_layer = layer->mutable_rtds_layer();
      rtds_layer->set_name(layer_resource_name);
      rtds_layer->mutable_rtds_config();
    }
    EXPECT_CALL(cm_, subscriptionFactory()).Times(layers_.size());
    ON_CALL(cm_.subscription_factory_, subscriptionFromConfigSource(_, _, _, _, _, _))
        .WillByDefault([this](const envoy::config::core::v3::ConfigSource&, absl::string_view,
                              Stats::Scope&, Config::SubscriptionCallbacks& callbacks,
                              Config::OpaqueResourceDecoderSharedPtr,
                              const Config::SubscriptionOptions&) -> Config::SubscriptionPtr {
          auto ret = std::make_unique<testing::NiceMock<Config::MockSubscription>>();
          rtds_subscriptions_.push_back(ret.get());
          rtds_callbacks_.push_back(&callbacks);
          return ret;
        });
    absl::StatusOr<std::unique_ptr<Runtime::LoaderImpl>> loader = Runtime::LoaderImpl::create(
        dispatcher_, tls_, config, local_info_, store_, generator_, validation_visitor_, *api_);
    THROW_IF_NOT_OK_REF(loader.status());
    loader_ = std::move(loader.value());
    THROW_IF_NOT_OK(loader_->initialize(cm_));
    for (auto* sub : rtds_subscriptions_) {
      EXPECT_CALL(*sub, start(_));
    }

    loader_->startRtdsSubscriptions(rtds_init_callback_.AsStdFunction());

    // Validate that the layer name is set properly for dynamic layers.
    EXPECT_EQ(layers_[0], loader_->snapshot().getLayers()[1]->name());

    EXPECT_EQ("whatevs", loader_->snapshot().get("foo").value().get());
    EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
    EXPECT_FALSE(loader_->snapshot().get("baz").has_value());

    EXPECT_EQ(0, store_.counter("runtime.load_error").value());
    EXPECT_EQ(1, store_.counter("runtime.load_success").value());
    EXPECT_EQ(2, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
    EXPECT_EQ(1 + layers_.size(),
              store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
  }

  void addLayer(absl::string_view name) { layers_.emplace_back(name); }

  void doOnConfigUpdateVerifyNoThrow(const envoy::service::runtime::v3::Runtime& runtime,
                                     uint32_t callback_index = 0) {
    const auto decoded_resources = TestUtility::decodeResources({runtime});
    EXPECT_OK(rtds_callbacks_[callback_index]->onConfigUpdate(decoded_resources.refvec_, ""));
  }

  void doDeltaOnConfigUpdateVerifyNoThrow(const envoy::service::runtime::v3::Runtime& runtime) {
    const auto decoded_resources = TestUtility::decodeResources({runtime});
    EXPECT_OK(rtds_callbacks_[0]->onConfigUpdate(decoded_resources.refvec_, {}, ""));
  }

  void doDeltaOnConfigRemovalVerifyNoThrow(const std::string& resource_name) {
    Protobuf::RepeatedPtrField<std::string> removed_resources;
    *removed_resources.Add() = resource_name;
    EXPECT_OK(rtds_callbacks_[0]->onConfigUpdate({}, removed_resources, ""));
  }

  std::vector<std::string> layers_{"some_resource"};
  std::vector<Config::SubscriptionCallbacks*> rtds_callbacks_;
  std::vector<Config::MockSubscription*> rtds_subscriptions_;
  MockFunction<void()> rtds_init_callback_;
};

// Empty resource lists are rejected.
TEST_F(RtdsLoaderImplTest, UnexpectedSizeEmpty) {
  setup();

  EXPECT_CALL(rtds_init_callback_, Call());
  EXPECT_EQ(rtds_callbacks_[0]->onConfigUpdate({}, "").message(),
            "Unexpected RTDS resource length, number of added resources 0, number of removed "
            "resources 0");

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(2, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

// > 1 length lists are rejected.
TEST_F(RtdsLoaderImplTest, UnexpectedSizeTooMany) {
  setup();

  const envoy::service::runtime::v3::Runtime runtime;
  const auto decoded_resources = TestUtility::decodeResources({runtime, runtime});

  EXPECT_CALL(rtds_init_callback_, Call());
  EXPECT_EQ(rtds_callbacks_[0]->onConfigUpdate(decoded_resources.refvec_, "").message(),
            "Unexpected RTDS resource length, number of added resources 2, number of removed "
            "resources 0");

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(2, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

// Validate behavior when the config fails delivery at the subscription level.
TEST_F(RtdsLoaderImplTest, FailureSubscription) {
  setup();

  EXPECT_CALL(rtds_init_callback_, Call());
  // onConfigUpdateFailed() should not be called for gRPC stream connection failure
  rtds_callbacks_[0]->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::FetchTimedout,
                                           {});

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(2, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

// Unexpected runtime resource name.
TEST_F(RtdsLoaderImplTest, WrongResourceName) {
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: other_resource
    layer:
      foo: bar
      baz: meh
  )EOF");
  const auto decoded_resources = TestUtility::decodeResources({runtime});
  EXPECT_EQ(rtds_callbacks_[0]->onConfigUpdate(decoded_resources.refvec_, "").message(),
            "Unexpected RTDS runtime (expecting some_resource): other_resource");

  EXPECT_EQ("whatevs", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_FALSE(loader_->snapshot().get("baz").has_value());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(1, store_.counter("runtime.load_success").value());
  EXPECT_EQ(2, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

TEST_F(RtdsLoaderImplTest, FrozenRestartFeaturesIgnoreRtds) {
  setup();
  loader_->freezeRestartFeatures();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      envoy.restart_features.test_feature: true
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  EXPECT_LOG_CONTAINS("error",
                      "ignoring envoy.restart_features.test_feature=true in layer some_resource",
                      doOnConfigUpdateVerifyNoThrow(runtime));
  EXPECT_FALSE(Runtime::runtimeFeatureEnabled("envoy.restart_features.test_feature"));
  EXPECT_FALSE(loader_->snapshot().runtimeFeatureEnabled("envoy.restart_features.test_feature"));
  EXPECT_EQ("true", loader_->snapshot()
                        .getLayers()[1]
                        ->values()
                        .at("envoy.restart_features.test_feature")
                        .raw_string_value_);
  EXPECT_EQ("frozen_restart_features", loader_->snapshot().getLayers().back()->name());
  EXPECT_EQ("false", loader_->snapshot()
                         .getLayers()
                         .back()
                         ->values()
                         .at("envoy.restart_features.test_feature")
                         .raw_string_value_);
  EXPECT_EQ(1, store_.counter("runtime.restart_feature_ignored").value());

  // The same ignored value is only logged and counted once.
  EXPECT_LOG_NOT_CONTAINS("error", "ignoring", doOnConfigUpdateVerifyNoThrow(runtime));
  EXPECT_EQ(1, store_.counter("runtime.restart_feature_ignored").value());
}

TEST_F(RtdsLoaderImplTest, FrozenRestartFeatureTopLayerWins) {
  layers_ = {"some_resource", "another_resource"};
  setup();
  loader_->freezeRestartFeatures();

  const auto lower = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      envoy.restart_features.test_feature: true
  )EOF");
  auto upper = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: another_resource
    layer:
      envoy.restart_features.test_feature: false
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doOnConfigUpdateVerifyNoThrow(lower, 0);
  EXPECT_EQ(1, store_.counter("runtime.restart_feature_ignored").value());
  EXPECT_LOG_NOT_CONTAINS("error", "ignoring", doOnConfigUpdateVerifyNoThrow(upper, 1));
  EXPECT_FALSE(Runtime::runtimeFeatureEnabled("envoy.restart_features.test_feature"));

  // The upper layer no longer hides the ignored lower value.
  upper = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: another_resource
    layer: {}
  )EOF");
  EXPECT_LOG_CONTAINS("error",
                      "ignoring envoy.restart_features.test_feature=true in layer some_resource",
                      doOnConfigUpdateVerifyNoThrow(upper, 1));
  EXPECT_FALSE(Runtime::runtimeFeatureEnabled("envoy.restart_features.test_feature"));
  EXPECT_EQ(2, store_.counter("runtime.restart_feature_ignored").value());
}

class RtdsLoaderImplFrozenRestartFeatureTest
    : public RtdsLoaderImplTest,
      public testing::WithParamInterface<std::pair<std::string, std::string>> {};

INSTANTIATE_TEST_SUITE_P(
    RemovedOrNonBool, RtdsLoaderImplFrozenRestartFeatureTest,
    testing::Values(std::make_pair("{}", "ignoring removal of envoy.restart_features.test_feature"),
                    std::make_pair("{envoy.restart_features.test_feature: foo}",
                                   "ignoring envoy.restart_features.test_feature=foo")));

TEST_P(RtdsLoaderImplFrozenRestartFeatureTest, KeepsValue) {
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      envoy.restart_features.test_feature: true
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doOnConfigUpdateVerifyNoThrow(runtime);
  EXPECT_TRUE(Runtime::runtimeFeatureEnabled("envoy.restart_features.test_feature"));

  loader_->freezeRestartFeatures();
  runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(
      absl::StrCat("name: some_resource\nlayer: ", GetParam().first));
  EXPECT_LOG_CONTAINS("error", GetParam().second, doOnConfigUpdateVerifyNoThrow(runtime));

  EXPECT_TRUE(Runtime::runtimeFeatureEnabled("envoy.restart_features.test_feature"));
  EXPECT_TRUE(loader_->snapshot().runtimeFeatureEnabled("envoy.restart_features.test_feature"));
  EXPECT_EQ("frozen_restart_features", loader_->snapshot().getLayers().back()->name());
  EXPECT_EQ(1, store_.counter("runtime.restart_feature_ignored").value());
}

// Successful update.
TEST_F(RtdsLoaderImplTest, OnConfigUpdateSuccess) {
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      foo: bar
      baz: meh
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("meh", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(2, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());

  runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      baz: saz
  )EOF");
  doOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_EQ("whatevs", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("saz", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(3, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

TEST_F(RtdsLoaderImplTest, UpdateCallbackRunsOnConfigUpdate) {
  setup();
  MockFunction<void()> update_cb;
  Common::CallbackHandlePtr handle = loader_->addUpdateCallback(update_cb.AsStdFunction());

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      foo: bar
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  EXPECT_CALL(update_cb, Call()).WillOnce([this]() {
    EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  });
  doOnConfigUpdateVerifyNoThrow(runtime);
}

// A snapshot that fails to load does not run the update callbacks.
TEST_F(RtdsLoaderImplTest, UpdateCallbackSkippedWhenSnapshotFailsToLoad) {
  setup();
  MockFunction<void()> update_cb;
  Common::CallbackHandlePtr handle = loader_->addUpdateCallback(update_cb.AsStdFunction());

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      foo: [bar]
  )EOF");
  EXPECT_CALL(update_cb, Call()).Times(0);
  const auto decoded_resources = TestUtility::decodeResources({runtime});
  EXPECT_FALSE(rtds_callbacks_[0]->onConfigUpdate(decoded_resources.refvec_, "").ok());
  EXPECT_EQ("whatevs", loader_->snapshot().get("foo").value().get());
}

TEST_F(RtdsLoaderImplTest, RuntimeFeatureRemovalRestoresRuntimeGuardDefault) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.test_feature_false", true);
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      envoy.reloadable_features.test_feature_false: false
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_FALSE(Runtime::runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));

  runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer: {}
  )EOF");
  doOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_TRUE(Runtime::runtimeFeatureEnabled("envoy.reloadable_features.test_feature_false"));
}

// Delta style successful update.
TEST_F(RtdsLoaderImplTest, DeltaOnConfigUpdateSuccess) {
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      foo: bar
      baz: meh
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doDeltaOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("meh", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(2, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());

  runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      baz: saz
  )EOF");
  doDeltaOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_EQ("whatevs", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("saz", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(3, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

// Delta style add and removal successful update.
TEST_F(RtdsLoaderImplTest, DeltaOnConfigUpdateWithRemovalSuccess) {
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      foo: bar
      baz: meh
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doDeltaOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("meh", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(2, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());

  doDeltaOnConfigRemovalVerifyNoThrow("some_resource");

  EXPECT_EQ("whatevs", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_FALSE(loader_->snapshot().get("baz").has_value());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(3, store_.counter("runtime.load_success").value());
  EXPECT_EQ(2, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

// Delta style removal failed.
TEST_F(RtdsLoaderImplTest, DeltaOnConfigUpdateWithRemovalFailure) {
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      foo: bar
      baz: meh
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doDeltaOnConfigUpdateVerifyNoThrow(runtime);

  // To verify the add succeeded.
  EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("meh", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(2, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());

  Protobuf::RepeatedPtrField<std::string> removed_resources;
  *removed_resources.Add() = "some_wrong_resource_name";
  EXPECT_EQ(rtds_callbacks_[0]->onConfigUpdate({}, removed_resources, "").message(),
            "Unexpected removal of unknown RTDS runtime layer "
            "some_wrong_resource_name, expected some_resource");

  // Removal failed, the keys point to the same value before the removal call.
  EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("meh", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(2, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(2, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

// Updates with multiple RTDS layers.
TEST_F(RtdsLoaderImplTest, MultipleRtdsLayers) {
  addLayer("another_resource");
  setup();

  EXPECT_EQ("whatevs", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_FALSE(loader_->snapshot().get("baz").has_value());

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      foo: bar
      baz: meh
  )EOF");
  EXPECT_CALL(rtds_init_callback_, Call());
  doOnConfigUpdateVerifyNoThrow(runtime, 0);

  EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("meh", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(2, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(3, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());

  runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: another_resource
    layer:
      baz: saz
  )EOF");
  doOnConfigUpdateVerifyNoThrow(runtime, 1);

  // Unlike in OnConfigUpdateSuccess, foo latches onto bar as the some_resource
  // layer still applies.
  EXPECT_EQ("bar", loader_->snapshot().get("foo").value().get());
  EXPECT_EQ("yar", loader_->snapshot().get("bar").value().get());
  EXPECT_EQ("saz", loader_->snapshot().get("baz").value().get());

  EXPECT_EQ(0, store_.counter("runtime.load_error").value());
  EXPECT_EQ(3, store_.counter("runtime.load_success").value());
  EXPECT_EQ(3, store_.gauge("runtime.num_keys", Stats::Gauge::ImportMode::NeverImport).value());
  EXPECT_EQ(3, store_.gauge("runtime.num_layers", Stats::Gauge::ImportMode::NeverImport).value());
}

TEST_F(RtdsLoaderImplTest, BadConfigSource) {
  Upstream::MockClusterManager cm_;
  EXPECT_CALL(cm_.subscription_factory_, subscriptionFromConfigSource(_, _, _, _, _, _))
      .WillOnce([]() -> Config::SubscriptionPtr {
        throw EnvoyException("bad config");
        return nullptr;
      });

  envoy::config::bootstrap::v3::LayeredRuntime config;
  auto* layer = config.add_layers();
  layer->set_name("some_other_resource");
  auto* rtds_layer = layer->mutable_rtds_layer();
  rtds_layer->set_name("some_resource");
  rtds_layer->mutable_rtds_config();

  EXPECT_CALL(cm_, subscriptionFactory());
  absl::StatusOr<std::unique_ptr<Runtime::LoaderImpl>> loader = Runtime::LoaderImpl::create(
      dispatcher_, tls_, config, local_info_, store_, generator_, validation_visitor_, *api_);

  EXPECT_THROW_WITH_MESSAGE(loader.value()->initialize(cm_).IgnoreError(), EnvoyException,
                            "bad config");
}

TEST_F(RtdsLoaderImplTest, BooleanToStringConversion) {
  setup();

  auto runtime = TestUtility::parseYaml<envoy::service::runtime::v3::Runtime>(R"EOF(
    name: some_resource
    layer:
      toggle: true
  )EOF");

  EXPECT_CALL(rtds_init_callback_, Call());
  doOnConfigUpdateVerifyNoThrow(runtime);

  EXPECT_EQ("true", loader_->snapshot().get("toggle").value().get());
}

TEST(NoRuntime, CachedFeatureEnabledDefaults) {
  EXPECT_FALSE(ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.test_feature_false"));
  EXPECT_TRUE(ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.test_feature_true"));
}

TEST(NoRuntime, CachedFeatureEnabledSeesOverrides) {
  const auto enabled = []() {
    return ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.test_feature_false");
  };
  EXPECT_FALSE(enabled());
  maybeSetRuntimeGuard("envoy.reloadable_features.test_feature_false", true);
  // Same call site, so the cached flag is reused and the new value is read.
  EXPECT_TRUE(enabled());
  maybeSetRuntimeGuard("envoy.reloadable_features.test_feature_false", false);
  EXPECT_FALSE(enabled());
}

TEST(NoRuntime, CachedFeatureEnabledUnknownFeature) {
  EXPECT_ENVOY_BUG(
      EXPECT_FALSE(ENVOY_RUNTIME_FEATURE_ENABLED("envoy.reloadable_features.not_a_feature")),
      "Unable to find runtime feature envoy.reloadable_features.not_a_feature");
}

} // namespace
} // namespace Runtime
} // namespace Envoy
