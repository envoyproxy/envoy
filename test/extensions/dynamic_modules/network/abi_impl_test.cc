#include <atomic>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

#include "envoy/config/overload/v3/overload.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/buffer/watermark_buffer.h"
#include "source/common/http/message_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/upstream/host_lookup_map.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/filters/network/dynamic_modules/filter.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/access_log/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/http/stream_reset_handler.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"

#include "absl/synchronization/mutex.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace NetworkFilters {

namespace {

// Test ObjectFactory that creates a StringAccessorImpl from bytes. Used to test the typed filter
// state ABI callbacks.
class TestTypedObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.typed_object"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    if (data == "BAD_VALUE") {
      return nullptr;
    }
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};

REGISTER_FACTORY(TestTypedObjectFactory, StreamInfo::FilterState::ObjectFactory);

// A second typed object factory under a distinct name, so a test can store two filter-state values
// and verify that consecutive getter calls do not invalidate each other.
class SecondTestTypedObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.typed_object_second"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return std::make_unique<Router::StringAccessorImpl>(data);
  }
};

REGISTER_FACTORY(SecondTestTypedObjectFactory, StreamInfo::FilterState::ObjectFactory);

// A filter state object that does not support serialization. Used to test the
// get_filter_state_typed fallback when serializeAsString() returns nullopt.
class NonSerializableObject : public StreamInfo::FilterState::Object {};

class NonSerializableObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return "envoy.test.non_serializable_object"; }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view) const override {
    return std::make_unique<NonSerializableObject>();
  }
};

REGISTER_FACTORY(NonSerializableObjectFactory, StreamInfo::FilterState::ObjectFactory);

// Tracking variables for watermark and scheduled callback invocations.
bool g_scheduled_called = false;
uint64_t g_scheduled_event_id = 0;
bool g_above_watermark_called = false;
bool g_below_watermark_called = false;
size_t g_write_buffer_drained_calls = 0;

void testOnScheduled(envoy_dynamic_module_type_network_filter_envoy_ptr,
                     envoy_dynamic_module_type_network_filter_module_ptr, uint64_t event_id) {
  g_scheduled_called = true;
  g_scheduled_event_id = event_id;
}

void testOnWriteBufferDrained(envoy_dynamic_module_type_network_filter_envoy_ptr,
                              envoy_dynamic_module_type_network_filter_module_ptr) {
  ++g_write_buffer_drained_calls;
}

// The bytes-sent callback that testOnReadThatFlushes runs, and the drained events the module had
// seen when that hook returned.
Network::Connection::BytesSentCb* g_bytes_sent_during_read = nullptr;
size_t g_write_buffer_drained_calls_during_read = 0;

envoy_dynamic_module_type_on_network_filter_data_status
testOnReadThatFlushes(envoy_dynamic_module_type_network_filter_envoy_ptr,
                      envoy_dynamic_module_type_network_filter_module_ptr, size_t, bool) {
  // Envoy's write path runs the bytes-sent callbacks inside this hook, as a flush from
  // start_downstream_secure_transport does.
  (*g_bytes_sent_during_read)(3);
  g_write_buffer_drained_calls_during_read = g_write_buffer_drained_calls;
  return envoy_dynamic_module_type_on_network_filter_data_status_Continue;
}

void testOnAboveWriteBufferHighWatermark(envoy_dynamic_module_type_network_filter_envoy_ptr,
                                         envoy_dynamic_module_type_network_filter_module_ptr) {
  g_above_watermark_called = true;
}

void testOnBelowWriteBufferLowWatermark(envoy_dynamic_module_type_network_filter_envoy_ptr,
                                        envoy_dynamic_module_type_network_filter_module_ptr) {
  g_below_watermark_called = true;
}

size_t g_http_callout_done_calls = 0;
uint64_t g_last_http_callout_id = 0;
envoy_dynamic_module_type_http_callout_result g_last_http_callout_result{};

void testOnHttpCalloutDone(envoy_dynamic_module_type_network_filter_envoy_ptr,
                           envoy_dynamic_module_type_network_filter_module_ptr, uint64_t callout_id,
                           envoy_dynamic_module_type_http_callout_result result,
                           envoy_dynamic_module_type_envoy_http_header*, size_t,
                           envoy_dynamic_module_type_envoy_buffer*, size_t) {
  g_http_callout_done_calls++;
  g_last_http_callout_id = callout_id;
  g_last_http_callout_result = result;
}

} // namespace

class DynamicModuleNetworkFilterAbiCallbackTest : public Event::TestUsingSimulatedTime,
                                                  public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("network_no_op", "c"), false);
    EXPECT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleNetworkFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    EXPECT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
    // Re-open stat creation so tests can call `define_*` from the test thread.
    filter_config_->stat_creation_frozen_ = false;

    filter_ = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);

    ON_CALL(read_callbacks_, connection()).WillByDefault(testing::ReturnRef(connection_));
    ON_CALL(connection_, dispatcher()).WillByDefault(testing::ReturnRef(worker_thread_dispatcher_));
    filter_->initializeReadFilterCallbacks(read_callbacks_);
    filter_->initializeWriteFilterCallbacks(write_callbacks_);
  }

  void TearDown() override {
    if (filter_) {
      filter_->onEvent(Network::ConnectionEvent::LocalClose);
    }
    filter_.reset();
    filter_config_.reset();
  }

  void* filterPtr() { return static_cast<void*>(filter_.get()); }

  // Calls a take callback and checks that its result agrees with the slice it hands over.
  envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr
  takeReadSlice(envoy_dynamic_module_type_network_filter_buffer_slice_data* data) {
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice = nullptr;
    const bool taken = envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice(
        filterPtr(), &slice, data);
    EXPECT_EQ(taken, slice != nullptr);
    return slice;
  }
  envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr
  takeWriteSlice(envoy_dynamic_module_type_network_filter_buffer_slice_data* data) {
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice = nullptr;
    const bool taken = envoy_dynamic_module_callback_network_filter_take_write_buffer_front_slice(
        filterPtr(), &slice, data);
    EXPECT_EQ(taken, slice != nullptr);
    return slice;
  }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  DynamicModuleNetworkFilterConfigSharedPtr filter_config_;
  std::shared_ptr<DynamicModuleNetworkFilter> filter_;
  NiceMock<Network::MockReadFilterCallbacks> read_callbacks_;
  NiceMock<Network::MockWriteFilterCallbacks> write_callbacks_;
  NiceMock<Network::MockConnection> connection_;
  NiceMock<Event::MockDispatcher> worker_thread_dispatcher_{"worker_0"};
};

// =============================================================================
// Tests for get_read_buffer_chunks with actual buffer.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetReadBufferChunksWithData) {
  Buffer::OwnedImpl buffer("hello world");
  filter_->setCurrentReadBufferForTest(&buffer);

  size_t size =
      envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks_size(filterPtr());
  EXPECT_GT(size, 0);

  std::vector<envoy_dynamic_module_type_envoy_buffer> result_buffer(size);
  bool success = envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks(
      filterPtr(), result_buffer.data());
  EXPECT_TRUE(success);
  size_t total_length =
      envoy_dynamic_module_callback_network_filter_get_read_buffer_size(filterPtr());
  EXPECT_EQ(11, total_length);
  EXPECT_GT(size, 0);

  filter_->setCurrentReadBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetReadBufferChunksNullBuffer) {
  size_t size =
      envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks_size(filterPtr());
  EXPECT_EQ(0, size);

  std::vector<envoy_dynamic_module_type_envoy_buffer> result_buffer(1);
  size_t total_length = envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks(
      filterPtr(), result_buffer.data());

  EXPECT_EQ(0, total_length);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetReadBufferChunksEmptyBuffer) {
  Buffer::OwnedImpl empty_buffer;
  filter_->setCurrentReadBufferForTest(&empty_buffer);

  size_t size =
      envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks_size(filterPtr());
  EXPECT_EQ(0, size);

  std::vector<envoy_dynamic_module_type_envoy_buffer> result_buffer(1);
  bool success = envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks(
      filterPtr(), result_buffer.data());
  EXPECT_TRUE(success);
  size_t total_length =
      envoy_dynamic_module_callback_network_filter_get_read_buffer_size(filterPtr());
  EXPECT_EQ(0, total_length);

  filter_->setCurrentReadBufferForTest(nullptr);
}

// =============================================================================
// Tests for get_write_buffer_chunks with actual buffer.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetWriteBufferChunksWithData) {
  Buffer::OwnedImpl buffer("test data");
  filter_->setCurrentWriteBufferForTest(&buffer);

  size_t size =
      envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks_size(filterPtr());
  EXPECT_GT(size, 0);

  std::vector<envoy_dynamic_module_type_envoy_buffer> result_buffer(size);
  bool success = envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks(
      filterPtr(), result_buffer.data());

  EXPECT_TRUE(success);
  size_t total_length =
      envoy_dynamic_module_callback_network_filter_get_write_buffer_size(filterPtr());
  EXPECT_EQ(9, total_length);
  EXPECT_GT(size, 0);

  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetWriteBufferChunksNullBuffer) {
  size_t size =
      envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks_size(filterPtr());
  EXPECT_EQ(0, size);

  std::vector<envoy_dynamic_module_type_envoy_buffer> result_buffer(1);
  size_t total_length = envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks(
      filterPtr(), result_buffer.data());

  EXPECT_EQ(0, total_length);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetWriteBufferChunksEmptyBuffer) {
  Buffer::OwnedImpl empty_buffer;
  filter_->setCurrentWriteBufferForTest(&empty_buffer);

  size_t size =
      envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks_size(filterPtr());
  EXPECT_EQ(0, size);

  std::vector<envoy_dynamic_module_type_envoy_buffer> result_buffer(1);
  bool success = envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks(
      filterPtr(), result_buffer.data());

  EXPECT_TRUE(success);
  size_t total_length =
      envoy_dynamic_module_callback_network_filter_get_write_buffer_size(filterPtr());
  EXPECT_EQ(0, total_length);

  filter_->setCurrentWriteBufferForTest(nullptr);
}

// =============================================================================
// Tests for drain_read_buffer.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainReadBufferWithData) {
  Buffer::OwnedImpl buffer("hello world");
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_callback_network_filter_drain_read_buffer(filterPtr(), 5);
  EXPECT_EQ(" world", buffer.toString());

  filter_->setCurrentReadBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainReadBufferMoreThanLength) {
  Buffer::OwnedImpl buffer("hi");
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_callback_network_filter_drain_read_buffer(filterPtr(), 100);
  EXPECT_EQ(0, buffer.length());

  filter_->setCurrentReadBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainReadBufferNullBuffer) {
  envoy_dynamic_module_callback_network_filter_drain_read_buffer(filterPtr(), 10);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainReadBufferZeroLength) {
  Buffer::OwnedImpl buffer("test");
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_callback_network_filter_drain_read_buffer(filterPtr(), 0);
  EXPECT_EQ("test", buffer.toString());

  filter_->setCurrentReadBufferForTest(nullptr);
}

// =============================================================================
// Tests for take_read_buffer_front_slice, take_write_buffer_front_slice and buffer_slice_delete.
// =============================================================================

// Socket reads land in slices with their own storage, so taking one hands the module the same bytes
// without a copy, one slice at a time, until the buffer is empty.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceMovesWithoutCopy) {
  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest("hello");
  buffer.appendSliceForTest(" world");
  const Buffer::RawSliceVector raw_slices = buffer.getRawSlices();
  ASSERT_EQ(2, raw_slices.size());
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_type_network_filter_buffer_slice_data first{nullptr, 0};
  auto* first_slice = takeReadSlice(&first);
  ASSERT_NE(nullptr, first_slice);
  EXPECT_EQ(raw_slices[0].mem_, first.ptr);
  EXPECT_EQ("hello", absl::string_view(first.ptr, first.length));
  EXPECT_EQ(" world", buffer.toString());

  envoy_dynamic_module_type_network_filter_buffer_slice_data second{nullptr, 0};
  auto* second_slice = takeReadSlice(&second);
  ASSERT_NE(nullptr, second_slice);
  EXPECT_EQ(raw_slices[1].mem_, second.ptr);
  EXPECT_EQ(" world", absl::string_view(second.ptr, second.length));
  EXPECT_EQ(0, buffer.length());

  envoy_dynamic_module_type_network_filter_buffer_slice_data none{nullptr, 7};
  EXPECT_EQ(nullptr, takeReadSlice(&none));
  EXPECT_EQ(nullptr, none.ptr);
  EXPECT_EQ(7, none.length);

  // The module owns writable bytes.
  first.ptr[0] = 'H';
  EXPECT_EQ("Hello", absl::string_view(first.ptr, first.length));

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(first_slice);
  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(second_slice);
  filter_->setCurrentReadBufferForTest(nullptr);
}

// An external fragment's slice has no storage of its own, so the module gets a copy, and the
// fragment is released when it leaves the buffer rather than when the module deletes the copy.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceCopiesExternalFragment) {
  const std::string external = "external";
  bool released = false;
  Buffer::BufferFragmentImpl fragment(
      external.data(), external.size(),
      [&released](const void*, size_t, const Buffer::BufferFragmentImpl*) { released = true; });
  Buffer::OwnedImpl buffer;
  buffer.addBufferFragment(fragment);
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  auto* slice = takeReadSlice(&data);
  ASSERT_NE(nullptr, slice);
  EXPECT_NE(external.data(), data.ptr);
  EXPECT_EQ(external, absl::string_view(data.ptr, data.length));
  EXPECT_TRUE(released);
  EXPECT_EQ(0, buffer.length());

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  filter_->setCurrentReadBufferForTest(nullptr);
}

// The slice's drain trackers run when it is taken, so a slice the module keeps holds no callback
// into the connection that produced it.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceRunsDrainTrackers) {
  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest("tracked");
  bool drained = false;
  buffer.addDrainTracker([&drained]() { drained = true; });
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  auto* slice = takeReadSlice(&data);
  ASSERT_NE(nullptr, slice);
  EXPECT_TRUE(drained);

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  filter_->setCurrentReadBufferForTest(nullptr);
}

// Taking bytes out of a watermark buffer lowers it as a drain does, so reading resumes.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceCrossesLowWatermark) {
  bool below_low = false;
  bool above_high = false;
  Buffer::WatermarkBuffer buffer([&below_low]() { below_low = true; },
                                 [&above_high]() { above_high = true; }, []() {});
  buffer.setWatermarks(4);
  buffer.add("0123456789");
  ASSERT_TRUE(above_high);
  filter_->setCurrentReadBufferForTest(&buffer);

  std::vector<envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr> slices;
  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  while (auto* slice = takeReadSlice(&data)) {
    slices.push_back(slice);
  }
  EXPECT_EQ(0, buffer.length());
  EXPECT_TRUE(below_low);

  for (auto* slice : slices) {
    envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  }
  filter_->setCurrentReadBufferForTest(nullptr);
}

// A slice outlives the filter and its buffer and can be freed on another thread.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakenSliceOutlivesFilterAndFreesOnAnotherThread) {
  envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice = nullptr;
  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  {
    Buffer::OwnedImpl buffer("kept");
    filter_->setCurrentReadBufferForTest(&buffer);
    slice = takeReadSlice(&data);
    filter_->setCurrentReadBufferForTest(nullptr);
  }
  ASSERT_NE(nullptr, slice);
  filter_->onEvent(Network::ConnectionEvent::LocalClose);
  filter_.reset();

  std::string seen;
  std::thread other([&]() {
    seen = std::string(data.ptr, data.length);
    envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  });
  other.join();
  EXPECT_EQ("kept", seen);
}

// A partly drained slice hands over only its remaining bytes.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceAfterPartialDrain) {
  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest("abcdef");
  const char* mem = static_cast<const char*>(buffer.frontSlice().mem_);
  buffer.drain(2);
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  auto* slice = takeReadSlice(&data);
  ASSERT_NE(nullptr, slice);
  EXPECT_EQ(mem + 2, data.ptr);
  EXPECT_EQ("cdef", absl::string_view(data.ptr, data.length));
  EXPECT_EQ(0, buffer.length());

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  filter_->setCurrentReadBufferForTest(nullptr);
}

// Outside on_read the take reaches the connection's read buffer, as the read getters do.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceFromConnectionBuffer) {
  Buffer::OwnedImpl connection_buffer;
  connection_buffer.appendSliceForTest("held");
  ON_CALL(read_callbacks_, readBuffer())
      .WillByDefault(testing::Return(makeOptRef<Buffer::Instance>(connection_buffer)));

  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  auto* slice = takeReadSlice(&data);
  ASSERT_NE(nullptr, slice);
  EXPECT_EQ("held", absl::string_view(data.ptr, data.length));
  EXPECT_EQ(0, connection_buffer.length());

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceNoBuffer) {
  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  EXPECT_EQ(nullptr, takeReadSlice(&data));

  Buffer::OwnedImpl empty;
  filter_->setCurrentReadBufferForTest(&empty);
  EXPECT_EQ(nullptr, takeReadSlice(&data));
  EXPECT_EQ(nullptr, data.ptr);
  filter_->setCurrentReadBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeWriteBufferFrontSlice) {
  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  // The write buffer exists only inside on_write.
  EXPECT_EQ(nullptr, takeWriteSlice(&data));

  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest("response");
  const void* mem = buffer.frontSlice().mem_;
  filter_->setCurrentWriteBufferForTest(&buffer);
  auto* slice = takeWriteSlice(&data);
  ASSERT_NE(nullptr, slice);
  EXPECT_EQ(mem, data.ptr);
  EXPECT_EQ("response", absl::string_view(data.ptr, data.length));
  EXPECT_EQ(0, buffer.length());

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  filter_->setCurrentWriteBufferForTest(nullptr);
}

// A drain releases the zero-length fragments behind the bytes it drains, so a take does too. The
// fragment between the two slices is released by the first take, not by the second.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeReadBufferFrontSliceReleasesEmptyFragment) {
  bool released = false;
  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest("first");
  buffer.addBufferFragment(*Buffer::OwnedBufferFragmentImpl::create(
                                absl::string_view("", 0),
                                [&released](const Buffer::OwnedBufferFragmentImpl* fragment) {
                                  released = true;
                                  delete fragment;
                                })
                                .release());
  buffer.appendSliceForTest("second");
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  auto* slice = takeReadSlice(&data);
  ASSERT_NE(nullptr, slice);
  EXPECT_EQ("first", absl::string_view(data.ptr, data.length));
  EXPECT_TRUE(released);
  EXPECT_EQ(1, buffer.sliceCount());

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  filter_->setCurrentReadBufferForTest(nullptr);
}

// The HTTP/1 codec ends each response with a zero-length fragment, whose release counts the
// response as written. Taking every slice of the response runs its drain trackers and releases
// that fragment, as draining it would.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeWriteBufferFrontSliceReleasesResponseEnd) {
  bool drained = false;
  bool released = false;
  Buffer::OwnedImpl buffer;
  buffer.appendSliceForTest("response");
  buffer.addDrainTracker([&drained]() { drained = true; });
  buffer.addBufferFragment(*Buffer::OwnedBufferFragmentImpl::create(
                                absl::string_view("", 0),
                                [&released](const Buffer::OwnedBufferFragmentImpl* fragment) {
                                  released = true;
                                  delete fragment;
                                })
                                .release());
  filter_->setCurrentWriteBufferForTest(&buffer);

  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  auto* slice = takeWriteSlice(&data);
  ASSERT_NE(nullptr, slice);
  EXPECT_EQ("response", absl::string_view(data.ptr, data.length));
  EXPECT_EQ(nullptr, takeWriteSlice(&data));
  EXPECT_TRUE(drained);
  EXPECT_TRUE(released);
  EXPECT_EQ(0, buffer.sliceCount());

  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  filter_->setCurrentWriteBufferForTest(nullptr);
}

// A take credits the slice's memory account before it returns, so a slice the module keeps, or
// frees on another thread, holds no charge against the stream that wrote it.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeWriteBufferFrontSliceCreditsMemoryAccount) {
  envoy::config::overload::v3::BufferFactoryConfig config;
  config.set_minimum_account_to_track_power_of_two(20);
  Buffer::WatermarkBufferFactory factory(config);
  Http::MockStreamResetHandler reset_handler;
  Buffer::BufferMemoryAccountSharedPtr account = factory.createAccount(reset_handler);
  auto* charged = static_cast<Buffer::BufferMemoryAccountImpl*>(account.get());
  {
    Buffer::OwnedImpl buffer(account);
    buffer.appendSliceForTest("response");
    ASSERT_EQ(4096, charged->balance());
    filter_->setCurrentWriteBufferForTest(&buffer);

    envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
    auto* slice = takeWriteSlice(&data);
    ASSERT_NE(nullptr, slice);
    EXPECT_EQ(0, charged->balance());
    filter_->setCurrentWriteBufferForTest(nullptr);

    std::thread other(
        [slice]() { envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice); });
    other.join();
    EXPECT_EQ(0, charged->balance());
  }
  account->clearDownstream();
}

// The write buffer is gone again once on_write returns.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeWriteBufferFrontSliceAfterOnWrite) {
  Buffer::OwnedImpl buffer("response");
  filter_->onWrite(buffer, false);

  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
  EXPECT_EQ(nullptr, takeWriteSlice(&data));
  EXPECT_EQ("response", buffer.toString());
}

// A missing out parameter fails before the slice leaves, so the buffer keeps its bytes.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, TakeFrontSliceNullOutParameters) {
  Buffer::OwnedImpl buffer("kept");
  filter_->setCurrentReadBufferForTest(&buffer);
  envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice = nullptr;
  envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};

  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice(
      filterPtr(), nullptr, &data));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice(
      filterPtr(), &slice, nullptr));
  EXPECT_EQ(nullptr, slice);
  EXPECT_EQ(nullptr, data.ptr);
  EXPECT_EQ("kept", buffer.toString());
  filter_->setCurrentReadBufferForTest(nullptr);

  Buffer::OwnedImpl write_buffer("kept");
  filter_->setCurrentWriteBufferForTest(&write_buffer);
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_take_write_buffer_front_slice(
      filterPtr(), nullptr, &data));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_take_write_buffer_front_slice(
      filterPtr(), &slice, nullptr));
  EXPECT_EQ(nullptr, slice);
  EXPECT_EQ(nullptr, data.ptr);
  EXPECT_EQ("kept", write_buffer.toString());
  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, BufferSliceDeleteIgnoresNull) {
  envoy_dynamic_module_callback_network_filter_buffer_slice_delete(nullptr);
}

// =============================================================================
// Tests for drain_write_buffer.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainWriteBufferWithData) {
  Buffer::OwnedImpl buffer("hello world");
  filter_->setCurrentWriteBufferForTest(&buffer);

  envoy_dynamic_module_callback_network_filter_drain_write_buffer(filterPtr(), 6);
  EXPECT_EQ("world", buffer.toString());

  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainWriteBufferMoreThanLength) {
  Buffer::OwnedImpl buffer("hi");
  filter_->setCurrentWriteBufferForTest(&buffer);

  envoy_dynamic_module_callback_network_filter_drain_write_buffer(filterPtr(), 100);
  EXPECT_EQ(0, buffer.length());

  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainWriteBufferZeroLength) {
  Buffer::OwnedImpl buffer("test");
  filter_->setCurrentWriteBufferForTest(&buffer);

  envoy_dynamic_module_callback_network_filter_drain_write_buffer(filterPtr(), 0);
  EXPECT_EQ("test", buffer.toString());

  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DrainWriteBufferNullBuffer) {
  envoy_dynamic_module_callback_network_filter_drain_write_buffer(filterPtr(), 10);
}

// =============================================================================
// Tests for prepend/append read buffer.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependReadBufferWithData) {
  Buffer::OwnedImpl buffer("world");
  filter_->setCurrentReadBufferForTest(&buffer);

  char data[] = "hello ";
  envoy_dynamic_module_type_module_buffer buf = {data, 6};
  envoy_dynamic_module_callback_network_filter_prepend_read_buffer(filterPtr(), buf);
  EXPECT_EQ("hello world", buffer.toString());

  filter_->setCurrentReadBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, AppendReadBufferWithData) {
  Buffer::OwnedImpl buffer("hello");
  filter_->setCurrentReadBufferForTest(&buffer);

  char data[] = " world";
  envoy_dynamic_module_type_module_buffer buf = {data, 6};
  envoy_dynamic_module_callback_network_filter_append_read_buffer(filterPtr(), buf);
  EXPECT_EQ("hello world", buffer.toString());

  filter_->setCurrentReadBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependAppendReadBufferNullBuffer) {
  char data[] = "test";
  envoy_dynamic_module_type_module_buffer buf = {data, 4};
  envoy_dynamic_module_callback_network_filter_prepend_read_buffer(filterPtr(), buf);
  envoy_dynamic_module_callback_network_filter_append_read_buffer(filterPtr(), buf);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependAppendReadBufferNullData) {
  Buffer::OwnedImpl buffer("test");
  filter_->setCurrentReadBufferForTest(&buffer);

  envoy_dynamic_module_type_module_buffer buf = {nullptr, 4};
  envoy_dynamic_module_callback_network_filter_prepend_read_buffer(filterPtr(), buf);
  envoy_dynamic_module_callback_network_filter_append_read_buffer(filterPtr(), buf);
  EXPECT_EQ("test", buffer.toString());

  filter_->setCurrentReadBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependAppendReadBufferZeroLength) {
  Buffer::OwnedImpl buffer("test");
  filter_->setCurrentReadBufferForTest(&buffer);

  char data[] = "x";
  envoy_dynamic_module_type_module_buffer buf = {data, 0};
  envoy_dynamic_module_callback_network_filter_prepend_read_buffer(filterPtr(), buf);
  envoy_dynamic_module_callback_network_filter_append_read_buffer(filterPtr(), buf);
  EXPECT_EQ("test", buffer.toString());

  filter_->setCurrentReadBufferForTest(nullptr);
}

// =============================================================================
// Tests for prepend/append write buffer.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependWriteBufferWithData) {
  Buffer::OwnedImpl buffer("world");
  filter_->setCurrentWriteBufferForTest(&buffer);

  char data[] = "hello ";
  envoy_dynamic_module_type_module_buffer buf = {data, 6};
  envoy_dynamic_module_callback_network_filter_prepend_write_buffer(filterPtr(), buf);
  EXPECT_EQ("hello world", buffer.toString());

  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, AppendWriteBufferWithData) {
  Buffer::OwnedImpl buffer("hello");
  filter_->setCurrentWriteBufferForTest(&buffer);

  char data[] = " world";
  envoy_dynamic_module_type_module_buffer buf = {data, 6};
  envoy_dynamic_module_callback_network_filter_append_write_buffer(filterPtr(), buf);
  EXPECT_EQ("hello world", buffer.toString());

  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependAppendWriteBufferNullBuffer) {
  char data[] = "test";
  envoy_dynamic_module_type_module_buffer buf = {data, 4};
  envoy_dynamic_module_callback_network_filter_prepend_write_buffer(filterPtr(), buf);
  envoy_dynamic_module_callback_network_filter_append_write_buffer(filterPtr(), buf);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependAppendWriteBufferNullData) {
  Buffer::OwnedImpl buffer("test");
  filter_->setCurrentWriteBufferForTest(&buffer);

  envoy_dynamic_module_type_module_buffer buf = {nullptr, 4};
  envoy_dynamic_module_callback_network_filter_prepend_write_buffer(filterPtr(), buf);
  envoy_dynamic_module_callback_network_filter_append_write_buffer(filterPtr(), buf);
  EXPECT_EQ("test", buffer.toString());

  filter_->setCurrentWriteBufferForTest(nullptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PrependAppendWriteBufferZeroLength) {
  Buffer::OwnedImpl buffer("test");
  filter_->setCurrentWriteBufferForTest(&buffer);

  char data[] = "x";
  envoy_dynamic_module_type_module_buffer buf = {data, 0};
  envoy_dynamic_module_callback_network_filter_prepend_write_buffer(filterPtr(), buf);
  envoy_dynamic_module_callback_network_filter_append_write_buffer(filterPtr(), buf);
  EXPECT_EQ("test", buffer.toString());

  filter_->setCurrentWriteBufferForTest(nullptr);
}

// =============================================================================
// Tests for write callback.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteWithData) {
  char data[] = "test data";
  envoy_dynamic_module_type_module_buffer buf = {data, 9};
  EXPECT_CALL(connection_, write(testing::_, false));
  envoy_dynamic_module_callback_network_filter_write(filterPtr(), buf, false);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteWithDataEndStream) {
  char data[] = "test";
  envoy_dynamic_module_type_module_buffer buf = {data, 4};
  EXPECT_CALL(connection_, write(testing::_, true));
  envoy_dynamic_module_callback_network_filter_write(filterPtr(), buf, true);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteEndStreamOnly) {
  envoy_dynamic_module_type_module_buffer buf = {nullptr, 0};
  EXPECT_CALL(connection_, write(testing::_, true));
  envoy_dynamic_module_callback_network_filter_write(filterPtr(), buf, true);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteNullDataNotEndStream) {
  envoy_dynamic_module_type_module_buffer buf = {nullptr, 0};
  EXPECT_CALL(connection_, write(testing::_, testing::_)).Times(0);
  envoy_dynamic_module_callback_network_filter_write(filterPtr(), buf, false);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteZeroLengthNotEndStream) {
  char data[] = "test";
  envoy_dynamic_module_type_module_buffer buf = {data, 0};
  EXPECT_CALL(connection_, write(testing::_, testing::_)).Times(0);
  envoy_dynamic_module_callback_network_filter_write(filterPtr(), buf, false);
}

// =============================================================================
// Tests for inject_read_data.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, InjectReadDataWithData) {
  char data[] = "injected";
  envoy_dynamic_module_type_module_buffer buf = {data, 8};
  EXPECT_CALL(read_callbacks_, injectReadDataToFilterChain(testing::_, false));
  envoy_dynamic_module_callback_network_filter_inject_read_data(filterPtr(), buf, false);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, InjectReadDataEmptyEndStream) {
  envoy_dynamic_module_type_module_buffer buf = {nullptr, 0};
  EXPECT_CALL(read_callbacks_, injectReadDataToFilterChain(testing::_, true));
  envoy_dynamic_module_callback_network_filter_inject_read_data(filterPtr(), buf, true);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, InjectReadDataNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  char data[] = "test";
  envoy_dynamic_module_type_module_buffer buf = {data, 4};
  envoy_dynamic_module_callback_network_filter_inject_read_data(static_cast<void*>(filter.get()),
                                                                buf, false);
}

// =============================================================================
// Tests for inject_write_data.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, InjectWriteDataWithData) {
  char data[] = "injected";
  envoy_dynamic_module_type_module_buffer buf = {data, 8};
  EXPECT_CALL(write_callbacks_, injectWriteDataToFilterChain(testing::_, false));
  envoy_dynamic_module_callback_network_filter_inject_write_data(filterPtr(), buf, false);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, InjectWriteDataEmptyEndStream) {
  envoy_dynamic_module_type_module_buffer buf = {nullptr, 0};
  EXPECT_CALL(write_callbacks_, injectWriteDataToFilterChain(testing::_, true));
  envoy_dynamic_module_callback_network_filter_inject_write_data(filterPtr(), buf, true);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, InjectWriteDataNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  char data[] = "test";
  envoy_dynamic_module_type_module_buffer buf = {data, 4};
  envoy_dynamic_module_callback_network_filter_inject_write_data(static_cast<void*>(filter.get()),
                                                                 buf, false);
}

// =============================================================================
// Tests for continue_reading.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ContinueReading) {
  EXPECT_CALL(read_callbacks_, continueReading());
  envoy_dynamic_module_callback_network_filter_continue_reading(filterPtr());
}

// =============================================================================
// Tests for close with all close types.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, CloseFlushWrite) {
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::FlushWrite,
                                 absl::string_view("dynamic_module_close")));
  envoy_dynamic_module_callback_network_filter_close(
      filterPtr(), envoy_dynamic_module_type_network_connection_close_type_FlushWrite);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, CloseNoFlush) {
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush,
                                 absl::string_view("dynamic_module_close")));
  envoy_dynamic_module_callback_network_filter_close(
      filterPtr(), envoy_dynamic_module_type_network_connection_close_type_NoFlush);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, CloseFlushWriteAndDelay) {
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::FlushWriteAndDelay,
                                 absl::string_view("dynamic_module_close")));
  envoy_dynamic_module_callback_network_filter_close(
      filterPtr(), envoy_dynamic_module_type_network_connection_close_type_FlushWriteAndDelay);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, CloseAbort) {
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::Abort,
                                 absl::string_view("dynamic_module_close")));
  envoy_dynamic_module_callback_network_filter_close(
      filterPtr(), envoy_dynamic_module_type_network_connection_close_type_Abort);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, CloseAbortReset) {
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::AbortReset,
                                 absl::string_view("dynamic_module_close")));
  envoy_dynamic_module_callback_network_filter_close(
      filterPtr(), envoy_dynamic_module_type_network_connection_close_type_AbortReset);
}

// =============================================================================
// Tests for get_connection_id.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetConnectionId) {
  EXPECT_CALL(connection_, id()).WillOnce(testing::Return(12345));
  uint64_t id = envoy_dynamic_module_callback_network_filter_get_connection_id(filterPtr());
  EXPECT_EQ(12345, id);
}

// =============================================================================
// Tests for get_remote_address.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetRemoteAddressWithIp) {
  auto address = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 8080);
  auto connection_info_provider =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  EXPECT_CALL(connection_, connectionInfoProvider())
      .WillOnce(testing::ReturnRef(*connection_info_provider));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_remote_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(result);
  EXPECT_EQ("1.2.3.4", absl::string_view(address_out.ptr, address_out.length));
  EXPECT_EQ(8080, port_out);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetRemoteAddressNullIp) {
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/test.sock");
  auto connection_info_provider = std::make_shared<Network::ConnectionInfoSetterImpl>(pipe, pipe);

  EXPECT_CALL(connection_, connectionInfoProvider())
      .WillOnce(testing::ReturnRef(*connection_info_provider));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_remote_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

// =============================================================================
// Tests for get_local_address.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetLocalAddressWithIp) {
  auto address = Network::Utility::parseInternetAddressNoThrow("5.6.7.8", 9090);
  auto connection_info_provider =
      std::make_shared<Network::ConnectionInfoSetterImpl>(address, address);

  EXPECT_CALL(connection_, connectionInfoProvider())
      .WillOnce(testing::ReturnRef(*connection_info_provider));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_local_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(result);
  EXPECT_EQ("5.6.7.8", absl::string_view(address_out.ptr, address_out.length));
  EXPECT_EQ(9090, port_out);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetLocalAddressNullIp) {
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/local.sock");
  auto connection_info_provider = std::make_shared<Network::ConnectionInfoSetterImpl>(pipe, pipe);

  EXPECT_CALL(connection_, connectionInfoProvider())
      .WillOnce(testing::ReturnRef(*connection_info_provider));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_local_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

// =============================================================================
// Tests for is_ssl.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, IsSslTrue) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(ssl));

  bool result = envoy_dynamic_module_callback_network_filter_is_ssl(filterPtr());
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, IsSslFalse) {
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(nullptr));

  bool result = envoy_dynamic_module_callback_network_filter_is_ssl(filterPtr());
  EXPECT_FALSE(result);
}

// =============================================================================
// Tests for disable_close.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DisableCloseTrue) {
  EXPECT_CALL(read_callbacks_, disableClose(true));
  envoy_dynamic_module_callback_network_filter_disable_close(filterPtr(), true);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DisableCloseFalse) {
  EXPECT_CALL(read_callbacks_, disableClose(false));
  envoy_dynamic_module_callback_network_filter_disable_close(filterPtr(), false);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, DisableCloseNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  envoy_dynamic_module_callback_network_filter_disable_close(static_cast<void*>(filter.get()),
                                                             true);
}

// =============================================================================
// Tests for close_with_details.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, CloseWithDetails) {
  const std::string details = "auth_failed";
  EXPECT_CALL(connection_.stream_info_,
              setConnectionTerminationDetails(absl::string_view(details)));
  EXPECT_CALL(connection_,
              close(Network::ConnectionCloseType::NoFlush, absl::string_view(details)));

  envoy_dynamic_module_callback_network_filter_close_with_details(
      filterPtr(), envoy_dynamic_module_type_network_connection_close_type_NoFlush,
      {const_cast<char*>(details.data()), details.size()});
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, CloseWithNullDetails) {
  EXPECT_CALL(connection_.stream_info_,
              setConnectionTerminationDetails(absl::string_view("dynamic_module_close")));
  EXPECT_CALL(connection_, close(Network::ConnectionCloseType::NoFlush,
                                 absl::string_view("dynamic_module_close")));

  envoy_dynamic_module_callback_network_filter_close_with_details(
      filterPtr(), envoy_dynamic_module_type_network_connection_close_type_NoFlush, {nullptr, 0});
}

// =============================================================================
// Tests for get_requested_server_name.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetRequestedServerName) {
  const std::string sni = "example.com";

  auto connection_info_provider = std::make_shared<NiceMock<Network::MockConnectionInfoProvider>>();
  EXPECT_CALL(*connection_info_provider, requestedServerName()).WillOnce(testing::Return(sni));
  EXPECT_CALL(connection_, connectionInfoProvider())
      .WillOnce(testing::ReturnRef(*connection_info_provider));

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok =
      envoy_dynamic_module_callback_network_filter_get_requested_server_name(filterPtr(), &result);

  EXPECT_TRUE(ok);
  EXPECT_EQ(sni.size(), result.length);
  EXPECT_EQ(sni, std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetRequestedServerNameEmpty) {
  // Test the case where SNI exists but is empty.
  const std::string empty_sni = "";

  auto connection_info_provider = std::make_shared<NiceMock<Network::MockConnectionInfoProvider>>();
  EXPECT_CALL(*connection_info_provider, requestedServerName())
      .WillOnce(testing::Return(empty_sni));
  EXPECT_CALL(connection_, connectionInfoProvider())
      .WillOnce(testing::ReturnRef(*connection_info_provider));

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok =
      envoy_dynamic_module_callback_network_filter_get_requested_server_name(filterPtr(), &result);

  EXPECT_FALSE(ok);
  EXPECT_EQ(0, result.length);
  EXPECT_EQ(nullptr, result.ptr);
}

// =============================================================================
// Tests for get_direct_remote_address.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDirectRemoteAddress) {
  // MockConnection initializes with a default address. We verify the ABI function returns it.
  // The default remote address in MockConnection is typically 127.0.0.3:0 or similar.

  envoy_dynamic_module_type_envoy_buffer address_out;
  uint32_t port_out = 0;
  bool ok = envoy_dynamic_module_callback_network_filter_get_direct_remote_address(
      filterPtr(), &address_out, &port_out);

  // Verify we got some address back (the mock's default).
  EXPECT_TRUE(ok);
  EXPECT_GT(address_out.length, 0);
  EXPECT_NE(nullptr, address_out.ptr);
  // Port might be 0 in the default mock.
}

// =============================================================================
// Tests for get_ssl_uri_sans.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslUriSans) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"spiffe://example.com/sa", "spiffe://example.com/sb"};
  EXPECT_CALL(connection_, ssl()).WillRepeatedly(testing::Return(ssl));
  EXPECT_CALL(*ssl, uriSanPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  // First get the size.
  size_t count = envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans_size(filterPtr());
  EXPECT_EQ(2, count);

  // Allocate array and populate.
  std::vector<envoy_dynamic_module_type_envoy_buffer> buffers(count);
  bool ok =
      envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans(filterPtr(), buffers.data());

  EXPECT_TRUE(ok);
  EXPECT_EQ("spiffe://example.com/sa", std::string(buffers[0].ptr, buffers[0].length));
  EXPECT_EQ("spiffe://example.com/sb", std::string(buffers[1].ptr, buffers[1].length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslUriSansNoSsl) {
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(nullptr));

  size_t count = envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans_size(filterPtr());
  EXPECT_EQ(0, count);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslUriSansEmpty) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans; // Empty vector
  EXPECT_CALL(connection_, ssl()).WillRepeatedly(testing::Return(ssl));
  EXPECT_CALL(*ssl, uriSanPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  size_t count = envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans_size(filterPtr());
  EXPECT_EQ(0, count);

  // Can still return OK with empty array. This returns 0.
  bool ok = envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans(filterPtr(), nullptr);
  EXPECT_TRUE(ok);
}

// =============================================================================
// Tests for get_ssl_dns_sans.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslDnsSans) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans = {"example.com", "www.example.com"};
  EXPECT_CALL(connection_, ssl()).WillRepeatedly(testing::Return(ssl));
  EXPECT_CALL(*ssl, dnsSansPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  // First get the size.
  size_t count = envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans_size(filterPtr());
  EXPECT_EQ(2, count);

  // Allocate array and populate.
  std::vector<envoy_dynamic_module_type_envoy_buffer> buffers(count);
  bool ok =
      envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans(filterPtr(), buffers.data());

  EXPECT_TRUE(ok);
  EXPECT_EQ("example.com", std::string(buffers[0].ptr, buffers[0].length));
  EXPECT_EQ("www.example.com", std::string(buffers[1].ptr, buffers[1].length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslDnsSansEmpty) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::vector<std::string> sans; // Empty vector
  EXPECT_CALL(connection_, ssl()).WillRepeatedly(testing::Return(ssl));
  EXPECT_CALL(*ssl, dnsSansPeerCertificate())
      .WillRepeatedly(testing::Return(absl::Span<const std::string>(sans)));

  size_t count = envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans_size(filterPtr());
  EXPECT_EQ(0, count);

  // Can still call get with empty array. This returns 0.
  bool ok = envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans(filterPtr(), nullptr);
  EXPECT_TRUE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslDnsSansNoSsl) {
  // Test the case where there's no SSL connection at all.
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(nullptr));

  // Size function should return false and set size to 0.
  size_t count = envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans_size(filterPtr());
  EXPECT_EQ(0, count);

  // Get function should return 0.
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(nullptr));
  bool ok = envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans(filterPtr(), nullptr);
  EXPECT_FALSE(ok);
}

// =============================================================================
// Tests for get_ssl_subject.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslSubject) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::string subject = "CN=example.com";
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(ssl));
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(testing::ReturnRef(subject));

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_filter_get_ssl_subject(filterPtr(), &result);

  EXPECT_TRUE(ok);
  EXPECT_EQ(subject.size(), result.length);
  EXPECT_EQ(subject, std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslSubjectNoSsl) {
  // Test the case where there's no SSL connection at all.
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(nullptr));

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_filter_get_ssl_subject(filterPtr(), &result);

  EXPECT_FALSE(ok);
  EXPECT_EQ(0, result.length);
  EXPECT_EQ(nullptr, result.ptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSslSubjectEmpty) {
  // Test the case where SSL exists but subject is empty.
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::string empty_subject = "";
  EXPECT_CALL(connection_, ssl()).WillOnce(testing::Return(ssl));
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(testing::ReturnRef(empty_subject));

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_filter_get_ssl_subject(filterPtr(), &result);

  EXPECT_TRUE(ok);
  EXPECT_EQ(0, result.length);
}

// =============================================================================
// Tests for Filter State.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetFilterStateBytes) {
  const std::string key = "test.key";
  const std::string value = "test.value";

  // FilterState in MockStreamInfo is a real FilterState object, not a mock.
  // We just need to ensure it's accessible and then test the round-trip.
  bool ok = envoy_dynamic_module_callback_network_set_filter_state_bytes(
      filterPtr(), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_TRUE(ok);

  // Verify by reading it back.
  envoy_dynamic_module_type_envoy_buffer result;
  ok = envoy_dynamic_module_callback_network_get_filter_state_bytes(
      filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(value.size(), result.length);
  EXPECT_EQ(value, std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetFilterStateBytesNonExisting) {
  const std::string key = "nonexistent.key";

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_get_filter_state_bytes(
      filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetFilterStateBytesEmptyValue) {
  // Test setting filter state with an empty value string.
  const std::string key = "test.key";
  const std::string empty_value = "";

  bool ok = envoy_dynamic_module_callback_network_set_filter_state_bytes(
      filterPtr(), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(empty_value.data()), empty_value.size()});
  EXPECT_TRUE(ok);

  // Verify by reading it back.
  envoy_dynamic_module_type_envoy_buffer result;
  ok = envoy_dynamic_module_callback_network_get_filter_state_bytes(
      filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(0, result.length);
}

// =============================================================================
// Tests for Typed Filter State.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetAndGetFilterStateTyped) {
  const std::string key = "envoy.test.typed_object";
  const std::string value = "test_cluster";

  bool ok = envoy_dynamic_module_callback_network_set_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_TRUE(ok);

  // Verify by reading it back via the typed getter.
  envoy_dynamic_module_type_envoy_buffer result;
  ok = envoy_dynamic_module_callback_network_get_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(value.size(), result.length);
  EXPECT_EQ(value, std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ConsecutiveFilterStateGettersStayValid) {
  const std::string key1 = "envoy.test.typed_object";
  const std::string value1 = "first_value";
  const std::string key2 = "envoy.test.typed_object_second";
  const std::string value2 = "second_value";
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_filter_state_typed(
      filterPtr(), {const_cast<char*>(key1.data()), key1.size()},
      {const_cast<char*>(value1.data()), value1.size()}));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_filter_state_typed(
      filterPtr(), {const_cast<char*>(key2.data()), key2.size()},
      {const_cast<char*>(value2.data()), value2.size()}));

  // The first view must stay valid after the second getter call.
  envoy_dynamic_module_type_envoy_buffer result1;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_filter_state_typed(
      filterPtr(), {const_cast<char*>(key1.data()), key1.size()}, &result1));
  envoy_dynamic_module_type_envoy_buffer result2;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_filter_state_typed(
      filterPtr(), {const_cast<char*>(key2.data()), key2.size()}, &result2));

  EXPECT_EQ(value1, std::string(result1.ptr, result1.length));
  EXPECT_EQ(value2, std::string(result2.ptr, result2.length));
}

// A nested hook keeps the outer scratch, and only the outermost hook clears it.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, FilterStateScratchClearedAtOutermostHook) {
  const std::string key = "envoy.test.typed_object";
  const std::string value = "value";
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()}));

  envoy_dynamic_module_type_envoy_buffer result;
  {
    DynamicModuleNetworkFilter::HookScope outer(*filter_);
    EXPECT_TRUE(envoy_dynamic_module_callback_network_get_filter_state_typed(
        filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result));
    {
      DynamicModuleNetworkFilter::HookScope inner(*filter_);
      EXPECT_TRUE(envoy_dynamic_module_callback_network_get_filter_state_typed(
          filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result));
    }
    // A nested hook does not clear the scratch.
    EXPECT_EQ(filter_->filterStateScratchSizeForTest(), 2);
  }
  // The outermost hook clears the scratch.
  EXPECT_EQ(filter_->filterStateScratchSizeForTest(), 0);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetFilterStateTypedNoFactory) {
  const std::string key = "nonexistent.factory.key";
  const std::string value = "some_value";

  bool ok = envoy_dynamic_module_callback_network_set_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetFilterStateTypedBadValue) {
  const std::string key = "envoy.test.typed_object";
  const std::string value = "BAD_VALUE";

  bool ok = envoy_dynamic_module_callback_network_set_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetFilterStateTypedNonExisting) {
  const std::string key = "envoy.test.typed_object";

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_get_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetFilterStateTypedNonSerializable) {
  // Set a non-serializable typed object via the factory.
  const std::string key = "envoy.test.non_serializable_object";
  const std::string value = "any_value";

  bool ok = envoy_dynamic_module_callback_network_set_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(value.data()), value.size()});
  EXPECT_TRUE(ok);

  // Attempting to get the value should fail because serializeAsString() returns nullopt.
  envoy_dynamic_module_type_envoy_buffer result;
  ok = envoy_dynamic_module_callback_network_get_filter_state_typed(
      filterPtr(), {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_FALSE(ok);
}

// =============================================================================
// Tests for onScheduled, onAboveWriteBufferHighWatermark, onBelowWriteBufferLowWatermark.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, OnScheduledInvokesModuleCallback) {
  // Set the function pointer to our test callback.
  filter_config_->on_network_filter_scheduled_ = testOnScheduled;
  g_scheduled_called = false;
  g_scheduled_event_id = 0;

  filter_->onScheduled(42);

  EXPECT_TRUE(g_scheduled_called);
  EXPECT_EQ(42, g_scheduled_event_id);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       OnAboveWriteBufferHighWatermarkInvokesModuleCallback) {
  // Set the function pointer to our test callback.
  filter_config_->on_network_filter_above_write_buffer_high_watermark_ =
      testOnAboveWriteBufferHighWatermark;
  g_above_watermark_called = false;

  filter_->onAboveWriteBufferHighWatermark();

  EXPECT_TRUE(g_above_watermark_called);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       OnBelowWriteBufferLowWatermarkInvokesModuleCallback) {
  // Set the function pointer to our test callback.
  filter_config_->on_network_filter_below_write_buffer_low_watermark_ =
      testOnBelowWriteBufferLowWatermark;
  g_below_watermark_called = false;

  filter_->onBelowWriteBufferLowWatermark();

  EXPECT_TRUE(g_below_watermark_called);
}

// =============================================================================
// Tests for Dynamic Metadata.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetAndGetDynamicMetadataString) {
  const std::string ns = "test.ns";
  const std::string key = "test.key";
  const std::string value = "test.value";

  // Set up a mutable metadata object that the mock will return.
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set the metadata.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, {const_cast<char*>(value.data()), value.size()});

  // Verify by reading it back.
  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(value.size(), result.length);
  EXPECT_EQ(value, std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicMetadataMergesInPlace) {
  const std::string ns = "test.ns";
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));

  // Sequential single sets accumulate under one namespace rather than replacing it.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k1", 2}, {"v1", 2});
  envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k2", 2}, 7.0);

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k1", 2}, &result));
  EXPECT_EQ("v1", std::string(result.ptr, result.length));
  double number = 0.0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k2", 2}, &number));
  EXPECT_DOUBLE_EQ(7.0, number);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicMetadataStringBatch) {
  const std::string ns = "test.ns";
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));

  envoy_dynamic_module_type_envoy_buffer result;

  // An empty batch is a no-op and must not create the namespace.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string_batch(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, nullptr, 0);
  EXPECT_TRUE(metadata.filter_metadata().empty());

  // A batch creates the namespace once and sets every entry.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> entries = {
      {"k1", 2, "v1", 2},
      {"k2", 2, "v2", 2},
  };
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string_batch(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, entries.data(), entries.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k1", 2}, &result));
  EXPECT_EQ("v1", std::string(result.ptr, result.length));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k2", 2}, &result));
  EXPECT_EQ("v2", std::string(result.ptr, result.length));

  // A later batch overwrites an existing key and merges new keys while leaving untouched keys
  // intact, proving the in place merge does not drop existing fields.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> merge = {
      {"k1", 2, "new", 3},
      {"k3", 2, "v3", 2},
  };
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string_batch(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, merge.data(), merge.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k1", 2}, &result));
  EXPECT_EQ("new", std::string(result.ptr, result.length));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k2", 2}, &result));
  EXPECT_EQ("v2", std::string(result.ptr, result.length));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"k3", 2}, &result));
  EXPECT_EQ("v3", std::string(result.ptr, result.length));

  // Within a single batch, a later entry with a duplicate key wins.
  std::vector<envoy_dynamic_module_type_module_key_value_pair> dup = {
      {"dup", 3, "first", 5},
      {"dup", 3, "last", 4},
  };
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string_batch(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, dup.data(), dup.size());
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()}, {"dup", 3}, &result));
  EXPECT_EQ("last", std::string(result.ptr, result.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicMetadataStruct) {
  const std::string ns = "test.ns";
  const auto& metadata = connection_.stream_info_.metadata_;
  // Only the two non-empty structs that parse reach the stream info.
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_)).Times(2);

  // A nested struct round trips into the namespace.
  Protobuf::Struct nested;
  (*(*nested.mutable_fields())["outer"].mutable_struct_value()->mutable_fields())["inner"]
      .set_string_value("value");
  (*nested.mutable_fields())["key"].set_string_value("old");
  std::string serialized;
  ASSERT_TRUE(nested.SerializeToString(&serialized));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
      filterPtr(), {ns.data(), ns.size()}, {serialized.data(), serialized.size()}));
  EXPECT_EQ("value", metadata.filter_metadata()
                         .at(ns)
                         .fields()
                         .at("outer")
                         .struct_value()
                         .fields()
                         .at("inner")
                         .string_value());

  // A later struct overwrites the keys it sets and keeps the others.
  Protobuf::Struct update;
  (*update.mutable_fields())["key"].set_string_value("new");
  ASSERT_TRUE(update.SerializeToString(&serialized));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
      filterPtr(), {ns.data(), ns.size()}, {serialized.data(), serialized.size()}));
  EXPECT_EQ("new", metadata.filter_metadata().at(ns).fields().at("key").string_value());
  EXPECT_TRUE(metadata.filter_metadata().at(ns).fields().contains("outer"));

  // An empty struct does not create the namespace, and a buffer that does not parse as a
  // google.protobuf.Struct is rejected.
  const std::string invalid = serialized + '\x0f';
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
      filterPtr(), {"empty.ns", 8}, {nullptr, 0}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
      filterPtr(), {ns.data(), ns.size()}, {invalid.data(), invalid.size()}));
  EXPECT_FALSE(metadata.filter_metadata().contains("empty.ns"));

  // A null pointer with a non-zero length violates the ABI contract and is rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
      filterPtr(), {ns.data(), ns.size()}, {nullptr, 8}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
      filterPtr(), {nullptr, 8}, {serialized.data(), serialized.size()}));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicTypedMetadata) {
  const std::string ns = "test.ns";
  const auto& typed_metadata = connection_.stream_info_.metadata_.typed_filter_metadata();
  Protobuf::StringValue payload;
  Protobuf::Any any;

  // A packed Any round trips into the typed metadata with its type URL preserved.
  payload.set_value("hello");
  ASSERT_TRUE(any.PackFrom(payload));
  std::string hello;
  ASSERT_TRUE(any.SerializeToString(&hello));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {hello.data(), hello.size()}));
  Protobuf::StringValue unpacked;
  ASSERT_TRUE(typed_metadata.at(ns).UnpackTo(&unpacked));
  EXPECT_EQ("hello", unpacked.value());

  // A later Any replaces the entry even when its value is empty.
  ASSERT_TRUE(any.PackFrom(Protobuf::StringValue()));
  std::string empty_value;
  ASSERT_TRUE(any.SerializeToString(&empty_value));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {empty_value.data(), empty_value.size()}));
  EXPECT_TRUE(typed_metadata.at(ns).value().empty());

  // An Any without a type URL and a buffer that does not parse as a google.protobuf.Any are
  // rejected.
  const std::string invalid = hello + '\x0f';
  EXPECT_FALSE(envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {nullptr, 0}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {invalid.data(), invalid.size()}));
  EXPECT_TRUE(typed_metadata.at(ns).Is<Protobuf::StringValue>());
  EXPECT_TRUE(typed_metadata.at(ns).value().empty());

  // A null pointer with a non-zero length violates the ABI contract and is rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
      filterPtr(), {ns.data(), ns.size()}, {nullptr, 8}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
      filterPtr(), {nullptr, 8}, {hello.data(), hello.size()}));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetAndGetDynamicMetadataNumber) {
  const std::string ns = "test.ns";
  const std::string key = "number.key";
  double value = 123.45;

  // Set up a mutable metadata object that the mock will return.
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set the metadata.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, value);

  // Verify by reading it back.
  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_DOUBLE_EQ(value, result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataStringNonExisting) {
  const std::string ns = "test.ns";
  const std::string key = "nonexistent.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));

  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataStringWrongType) {
  const std::string ns = "test.ns";
  const std::string key = "number.key";

  // Set up metadata with a number value, not a string.
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set as number first.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, 123.45);

  // Try to get as string. It should fail because it's a number.
  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataNumberNonExistingNamespace) {
  const std::string ns = "nonexistent.ns";
  const std::string key = "test.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));

  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataNumberNonExistingKey) {
  const std::string ns = "test.ns";
  const std::string key = "nonexistent.key";

  // Set up metadata with a different key.
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set a different key.
  const std::string other_key = "other.key";
  envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(other_key.data()), other_key.size()}, 456.78);

  // Try to get non-existent key.
  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataNumberWrongType) {
  const std::string ns = "test.ns";
  const std::string key = "string.key";

  // Set up metadata with a string value, not a number.
  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set as string first.
  const std::string value = "test.value";
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, {const_cast<char*>(value.data()), value.size()});

  // Try to get as number. It should fail because it's a string.
  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicMetadataStringEmptyValue) {
  // Test setting dynamic metadata with an empty string value.
  const std::string ns = "test.ns";
  const std::string key = "empty.key";
  const std::string empty_value = "";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()},
      {const_cast<char*>(empty_value.data()), empty_value.size()});

  // Verify by reading it back.
  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_EQ(0, result.length);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicMetadataNumberZero) {
  // Test setting dynamic metadata with a zero number value (boundary case).
  const std::string ns = "test.ns";
  const std::string key = "zero.key";
  const double zero_value = 0.0;

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, zero_value);

  // Verify by reading it back.
  double result = 999.0;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_DOUBLE_EQ(zero_value, result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicMetadataNumberNegative) {
  // Test setting dynamic metadata with a negative number value (boundary case).
  const std::string ns = "test.ns";
  const std::string key = "negative.key";
  const double negative_value = -123.456;

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, negative_value);

  // Verify by reading it back.
  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_DOUBLE_EQ(negative_value, result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetAndGetDynamicMetadataBool) {
  const std::string ns = "test.ns";
  const std::string key = "bool.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set the metadata to true.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, true);

  // Verify by reading it back.
  bool result = false;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetDynamicMetadataBoolOverwrite) {
  // Test overwriting a bool metadata value from true to false.
  const std::string ns = "test.ns";
  const std::string key = "bool.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set the metadata to true.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, true);

  bool result = false;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_TRUE(result);

  // Overwrite with false.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, false);

  ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);
  EXPECT_TRUE(ok);
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataBoolNonExistingNamespace) {
  const std::string ns = "nonexistent.ns";
  const std::string key = "test.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));

  bool result = false;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataBoolNonExistingKey) {
  const std::string ns = "test.ns";
  const std::string key = "nonexistent.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set a different key.
  const std::string other_key = "other.key";
  envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(other_key.data()), other_key.size()}, true);

  // Try to get non-existent key.
  bool result = false;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataBoolWrongType) {
  const std::string ns = "test.ns";
  const std::string key = "string.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set as string first.
  const std::string value = "test.value";
  envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, {const_cast<char*>(value.data()), value.size()});

  // Try to get as bool. It should fail because it's a string.
  bool result = false;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataStringWrongTypeBool) {
  const std::string ns = "test.ns";
  const std::string key = "bool.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set as bool first.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, true);

  // Try to get as string. It should fail because it's a bool.
  envoy_dynamic_module_type_envoy_buffer result;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetDynamicMetadataNumberWrongTypeBool) {
  const std::string ns = "test.ns";
  const std::string key = "bool.key";

  envoy::config::core::v3::Metadata metadata;
  EXPECT_CALL(connection_.stream_info_, dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(connection_.stream_info_, setDynamicMetadata(ns, testing::_))
      .WillRepeatedly(testing::SaveArg<1>(&(*metadata.mutable_filter_metadata())[ns]));

  // Set as bool first.
  envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, true);

  // Try to get as number. It should fail because it's a bool.
  double result = 0.0;
  bool ok = envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
      filterPtr(), {const_cast<char*>(ns.data()), ns.size()},
      {const_cast<char*>(key.data()), key.size()}, &result);

  EXPECT_FALSE(ok);
}

// =============================================================================
// Tests for socket options.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetAndGetSocketOptionInt) {
  const int64_t level = 1;
  const int64_t name = 2;
  const int64_t value = 12345;
  envoy_dynamic_module_callback_network_set_socket_option_int(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind, value);

  int64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_socket_option_int(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind, &result));
  EXPECT_EQ(value, result);
}

// A level, name, or value outside the int range is skipped so a truncated option is never applied
// or stored.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetSocketOptionSkipsOutOfRange) {
  const int64_t too_large = static_cast<int64_t>(std::numeric_limits<int>::max()) + 1;
  const int64_t too_small = static_cast<int64_t>(std::numeric_limits<int>::min()) - 1;
  envoy_dynamic_module_callback_network_set_socket_option_int(
      filterPtr(), too_large, 2, envoy_dynamic_module_type_socket_option_state_Prebind, 123);
  envoy_dynamic_module_callback_network_set_socket_option_int(
      filterPtr(), 1, 2, envoy_dynamic_module_type_socket_option_state_Prebind, too_large);

  const std::string bytes = "x";
  envoy_dynamic_module_callback_network_set_socket_option_bytes(
      filterPtr(), too_small, 2, envoy_dynamic_module_type_socket_option_state_Bound,
      {bytes.data(), bytes.size()});

  EXPECT_EQ(0, envoy_dynamic_module_callback_network_get_socket_options_size(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetAndGetSocketOptionBytes) {
  const int64_t level = 3;
  const int64_t name = 4;
  const std::string value = "socket-bytes";
  envoy_dynamic_module_callback_network_set_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      {value.data(), value.size()});

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound, &result));
  EXPECT_EQ(value, std::string(result.ptr, result.length));
}

// A module that sets the same option twice reads back the latest value, not the first one stored.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SocketOptionLatestValueWins) {
  const int64_t level = 7;
  const int64_t name = 8;
  const std::string first = "first";
  const std::string second = "second";
  envoy_dynamic_module_callback_network_set_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      {first.data(), first.size()});
  envoy_dynamic_module_callback_network_set_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      {second.data(), second.size()});

  envoy_dynamic_module_type_envoy_buffer result;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound, &result));
  EXPECT_EQ(second, std::string(result.ptr, result.length));
}

// A module that sets the same int option twice reads back the latest value, not the first stored.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SocketOptionIntLatestValueWins) {
  const int64_t level = 11;
  const int64_t name = 12;
  envoy_dynamic_module_callback_network_set_socket_option_int(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind, 100);
  envoy_dynamic_module_callback_network_set_socket_option_int(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind, 200);

  int64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_socket_option_int(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Prebind, &result));
  EXPECT_EQ(200, result);
}

// A bytes option view keeps a stable address as more options are appended, so a module holding the
// view never reads freed memory where the old vector backed store would have reallocated.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SocketOptionBytesViewSurvivesAppends) {
  const int64_t level = 9;
  const int64_t name = 10;
  const std::string value = "stable-bytes";
  envoy_dynamic_module_callback_network_set_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound,
      {value.data(), value.size()});

  envoy_dynamic_module_type_envoy_buffer first_view;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound, &first_view));
  const char* first_ptr = first_view.ptr;

  // Append enough options to force a reallocation of the old vector backed store.
  for (int64_t i = 0; i < 256; ++i) {
    const std::string filler = "filler";
    envoy_dynamic_module_callback_network_set_socket_option_bytes(
        filterPtr(), 1000 + i, 1000 + i, envoy_dynamic_module_type_socket_option_state_Bound,
        {filler.data(), filler.size()});
  }

  envoy_dynamic_module_type_envoy_buffer second_view;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_get_socket_option_bytes(
      filterPtr(), level, name, envoy_dynamic_module_type_socket_option_state_Bound, &second_view));
  // The stored element never moved, so the address is unchanged and the bytes are intact.
  EXPECT_EQ(first_ptr, second_view.ptr);
  EXPECT_EQ(value, std::string(second_view.ptr, second_view.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSocketOptionIntMissing) {
  int64_t value = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_network_get_socket_option_int(
      filterPtr(), 99, 100, envoy_dynamic_module_type_socket_option_state_Prebind, &value));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSocketOptionBytesMissing) {
  envoy_dynamic_module_type_envoy_buffer value_out;
  EXPECT_FALSE(envoy_dynamic_module_callback_network_get_socket_option_bytes(
      filterPtr(), 99, 100, envoy_dynamic_module_type_socket_option_state_Bound, &value_out));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ListSocketOptions) {
  // Add two options.
  envoy_dynamic_module_callback_network_set_socket_option_int(
      filterPtr(), 10, 11, envoy_dynamic_module_type_socket_option_state_Prebind, 7);
  const std::string bytes_val = "opt-bytes";
  envoy_dynamic_module_callback_network_set_socket_option_bytes(
      filterPtr(), 12, 13, envoy_dynamic_module_type_socket_option_state_Listening,
      {bytes_val.data(), bytes_val.size()});

  const size_t size = envoy_dynamic_module_callback_network_get_socket_options_size(filterPtr());
  EXPECT_EQ(2, size);

  std::vector<envoy_dynamic_module_type_socket_option> options(size);
  envoy_dynamic_module_callback_network_get_socket_options(filterPtr(), options.data());

  // Verify first option (int).
  EXPECT_EQ(10, options[0].level);
  EXPECT_EQ(11, options[0].name);
  EXPECT_EQ(envoy_dynamic_module_type_socket_option_value_type_Int, options[0].value_type);
  EXPECT_EQ(7, options[0].int_value);

  // Verify second option (bytes).
  EXPECT_EQ(12, options[1].level);
  EXPECT_EQ(13, options[1].name);
  EXPECT_EQ(envoy_dynamic_module_type_socket_option_value_type_Bytes, options[1].value_type);
  EXPECT_EQ(bytes_val, std::string(options[1].byte_value.ptr, options[1].byte_value.length));
}

// =============================================================================
// Tests for send_http_callout.
// =============================================================================

class DynamicModuleNetworkFilterHttpCalloutTest : public testing::Test {
public:
  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("network_no_op", "c"), false);
    EXPECT_OK(dynamic_module);

    auto filter_config_or_status = newDynamicModuleNetworkFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    EXPECT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
    // Re-open stat creation so tests can call `define_*` from the test thread.
    filter_config_->stat_creation_frozen_ = false;

    filter_ = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);

    ON_CALL(connection_, dispatcher()).WillByDefault(testing::ReturnRef(worker_thread_dispatcher_));
    ON_CALL(read_callbacks_, connection()).WillByDefault(testing::ReturnRef(connection_));

    filter_->initializeReadFilterCallbacks(read_callbacks_);
    filter_->initializeWriteFilterCallbacks(write_callbacks_);
  }

  void TearDown() override {
    if (filter_) {
      filter_->onEvent(Network::ConnectionEvent::LocalClose);
    }
    filter_.reset();
  }

  void* filterPtr() { return static_cast<void*>(filter_.get()); }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  DynamicModuleNetworkFilterConfigSharedPtr filter_config_;
  std::shared_ptr<DynamicModuleNetworkFilter> filter_;
  NiceMock<Network::MockReadFilterCallbacks> read_callbacks_;
  NiceMock<Network::MockWriteFilterCallbacks> write_callbacks_;
  NiceMock<Network::MockConnection> connection_;
  NiceMock<Event::MockDispatcher> worker_thread_dispatcher_{"worker_0"};
};

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutClusterNotFound) {
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("nonexistent_cluster"))
      .WillOnce(testing::Return(nullptr));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"nonexistent_cluster", 19}, headers.data(), headers.size(),
      {nullptr, 0}, 5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound, result);
  EXPECT_EQ(0, callout_id);
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutMissingRequiredHeaders) {
  uint64_t callout_id = 0;
  // Missing :method header.
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders, result);
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutCannotCreateRequest) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::Return(nullptr));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest, result);
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutSuccess) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::Return(&request));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "POST", .value_length = 4},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/api/v1/data", .value_length = 12},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "api.example.com", .value_length = 15},
      {.key_ptr = "content-type",
       .key_length = 12,
       .value_ptr = "application/json",
       .value_length = 16},
  };

  const char* body_data = R"({"key": "value"})";
  envoy_dynamic_module_type_module_buffer body = {body_data, strlen(body_data)};

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), body, 5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_GT(callout_id, 0);

  EXPECT_CALL(request, cancel());
  filter_.reset();
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutSuccessWithCallback) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_GT(callout_id, 0);
  EXPECT_NE(nullptr, captured_callback);

  // Simulate a successful response. Note: on_network_filter_http_callout_done_ is nullptr
  // for network_no_op module, so the callback will silently return without calling the module.
  Http::ResponseMessagePtr response =
      std::make_unique<Http::ResponseMessageImpl>(Http::ResponseHeaderMapImpl::create());
  response->headers().setStatus(200);
  response->body().add("response body");
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onSuccess(request, std::move(response));

  filter_.reset();
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutFailureReset) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_NE(nullptr, captured_callback);

  // Simulate a failure with Reset reason.
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onFailure(request, Http::AsyncClient::FailureReason::Reset);

  filter_.reset();
}

// A callout failure reaches the module from a posted callback, which does nothing once the filter
// is gone.
TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutFailureIsPosted) {
  filter_config_->on_network_filter_http_callout_done_ = testOnHttpCalloutDone;
  g_http_callout_done_calls = 0;
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillRepeatedly(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillRepeatedly(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillRepeatedly(
          testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                           captured_callback = &cb;
                         }),
                         testing::Return(&request)));
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };
  for (const bool destroy_filter : {false, true}) {
    uint64_t callout_id = 0;
    EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success,
              envoy_dynamic_module_callback_network_filter_http_callout(
                  filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(),
                  {nullptr, 0}, 5000));
    ASSERT_NE(nullptr, captured_callback);

    Event::PostCb posted_cb;
    EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
      posted_cb = std::move(cb);
    });
    const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
        ->onFailure(request, Http::AsyncClient::FailureReason::Reset);
    ASSERT_NE(nullptr, posted_cb);
    if (destroy_filter) {
      filter_.reset();
    }
    EXPECT_EQ(0, g_http_callout_done_calls);
    posted_cb();
    EXPECT_EQ(destroy_filter ? 0 : 1, g_http_callout_done_calls);
    if (!destroy_filter) {
      EXPECT_EQ(callout_id, g_last_http_callout_id);
      EXPECT_EQ(envoy_dynamic_module_type_http_callout_result_Reset, g_last_http_callout_result);
    }
    g_http_callout_done_calls = 0;
  }
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, SendHttpCalloutFailureExceedResponseBufferLimit) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  EXPECT_NE(nullptr, captured_callback);

  // Simulate a failure with ExceedResponseBufferLimit reason.
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onFailure(request, Http::AsyncClient::FailureReason::ExceedResponseBufferLimit);

  filter_.reset();
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, OnBeforeFinalizeUpstreamSpanNoop) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);
  const Http::AsyncClient::Callbacks* captured_callback = nullptr;

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::DoAll(testing::WithArg<1>([&](const Http::AsyncClient::Callbacks& cb) {
                                 captured_callback = &cb;
                               }),
                               testing::Return(&request)));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);
  ASSERT_NE(nullptr, captured_callback);

  // No-op path: should be safe to call and not crash.
  Envoy::Tracing::MockSpan span;
  const_cast<Http::AsyncClient::Callbacks*>(captured_callback)
      ->onBeforeFinalizeUpstreamSpan(span, nullptr);

  EXPECT_CALL(request, cancel());
  filter_.reset();
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetRemoteAddressNullProvider) {
  // Return a provider whose remote address is null to hit address == nullptr.
  NiceMock<Network::MockConnectionInfoProvider> cip;
  Network::Address::InstanceConstSharedPtr null_addr;
  EXPECT_CALL(cip, remoteAddress()).WillOnce(testing::ReturnRef(null_addr));
  EXPECT_CALL(connection_, connectionInfoProvider()).WillOnce(testing::ReturnRef(cip));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_remote_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, address_out.length);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSocketOptionIntNullOut) {
  auto state = envoy_dynamic_module_type_socket_option_state_Prebind;
  // null output pointer should return false
  bool ok = envoy_dynamic_module_callback_network_get_socket_option_int(filterPtr(), 1, 2, state,
                                                                        nullptr);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetSocketOptionBytesNullOut) {
  auto state = envoy_dynamic_module_type_socket_option_state_Prebind;
  bool ok = envoy_dynamic_module_callback_network_get_socket_option_bytes(filterPtr(), 1, 2, state,
                                                                          nullptr);
  EXPECT_FALSE(ok);
}

TEST_F(DynamicModuleNetworkFilterHttpCalloutTest, FilterDestructionCancelsPendingCallouts) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  NiceMock<Http::MockAsyncClient> async_client;
  Http::MockAsyncClientRequest request(&async_client);

  EXPECT_CALL(cluster_manager_, getThreadLocalCluster("test_cluster"))
      .WillOnce(testing::Return(&cluster));
  EXPECT_CALL(cluster, httpAsyncClient()).WillOnce(testing::ReturnRef(async_client));
  EXPECT_CALL(async_client, send_(testing::_, testing::_, testing::_))
      .WillOnce(testing::Return(&request));

  uint64_t callout_id = 0;
  std::vector<envoy_dynamic_module_type_module_http_header> headers = {
      {.key_ptr = ":method", .key_length = 7, .value_ptr = "GET", .value_length = 3},
      {.key_ptr = ":path", .key_length = 5, .value_ptr = "/test", .value_length = 5},
      {.key_ptr = "host", .key_length = 4, .value_ptr = "example.com", .value_length = 11},
  };

  auto result = envoy_dynamic_module_callback_network_filter_http_callout(
      filterPtr(), &callout_id, {"test_cluster", 12}, headers.data(), headers.size(), {nullptr, 0},
      5000);

  EXPECT_EQ(envoy_dynamic_module_type_http_callout_init_result_Success, result);

  EXPECT_CALL(request, cancel());
  // Destroy the filter. This should cancel all pending callouts.
  filter_.reset();
}

// =============================================================================
// Tests for cluster host count.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetClusterHostCountClusterNotFound) {
  std::string cluster_name = "nonexistent_cluster";
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(nullptr));

  size_t total = 0, healthy = 0, degraded = 0;
  envoy_dynamic_module_type_module_buffer name_buf = {cluster_name.data(), cluster_name.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
      filterPtr(), name_buf, 0, &total, &healthy, &degraded));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetClusterHostCountInvalidPriority) {
  std::string cluster_name = "test_cluster";
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Priority 99 should exceed available priorities.
  size_t total = 0, healthy = 0, degraded = 0;
  envoy_dynamic_module_type_module_buffer name_buf = {cluster_name.data(), cluster_name.size()};
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
      filterPtr(), name_buf, 99, &total, &healthy, &degraded));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetClusterHostCountSuccess) {
  std::string cluster_name = "test_cluster";
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillOnce(testing::Return(&thread_local_cluster));

  // Set up hosts in the mock host set.
  auto* mock_host_set = thread_local_cluster.cluster_.priority_set_.getMockHostSet(0);
  mock_host_set->hosts_.resize(5);
  mock_host_set->healthy_hosts_.resize(3);
  mock_host_set->degraded_hosts_.resize(1);

  size_t total = 0, healthy = 0, degraded = 0;
  envoy_dynamic_module_type_module_buffer name_buf = {cluster_name.data(), cluster_name.size()};
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
      filterPtr(), name_buf, 0, &total, &healthy, &degraded));
  EXPECT_EQ(total, 5);
  EXPECT_EQ(healthy, 3);
  EXPECT_EQ(degraded, 1);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetClusterHostCountNullOutputParams) {
  std::string cluster_name = "test_cluster";
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillRepeatedly(testing::Return(&thread_local_cluster));

  auto* mock_host_set = thread_local_cluster.cluster_.priority_set_.getMockHostSet(0);
  mock_host_set->hosts_.resize(10);
  mock_host_set->healthy_hosts_.resize(8);
  mock_host_set->degraded_hosts_.resize(2);

  envoy_dynamic_module_type_module_buffer name_buf = {cluster_name.data(), cluster_name.size()};

  // Call with nullptr for some output params - should still succeed.
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
      filterPtr(), name_buf, 0, nullptr, nullptr, nullptr));

  // Call with only total.
  size_t total = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
      filterPtr(), name_buf, 0, &total, nullptr, nullptr));
  EXPECT_EQ(total, 10);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetClusterHostCountDifferentPriority) {
  std::string cluster_name = "test_cluster";
  NiceMock<Upstream::MockThreadLocalCluster> thread_local_cluster;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{cluster_name}))
      .WillRepeatedly(testing::Return(&thread_local_cluster));

  // Set up priority 0 with 5 hosts.
  auto* mock_host_set_0 = thread_local_cluster.cluster_.priority_set_.getMockHostSet(0);
  mock_host_set_0->hosts_.resize(5);
  mock_host_set_0->healthy_hosts_.resize(5);
  mock_host_set_0->degraded_hosts_.resize(0);

  // Set up priority 1 with 3 hosts.
  auto* mock_host_set_1 = thread_local_cluster.cluster_.priority_set_.getMockHostSet(1);
  mock_host_set_1->hosts_.resize(3);
  mock_host_set_1->healthy_hosts_.resize(2);
  mock_host_set_1->degraded_hosts_.resize(1);

  envoy_dynamic_module_type_module_buffer name_buf = {cluster_name.data(), cluster_name.size()};

  // Check priority 0.
  size_t total = 0, healthy = 0, degraded = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
      filterPtr(), name_buf, 0, &total, &healthy, &degraded));
  EXPECT_EQ(total, 5);
  EXPECT_EQ(healthy, 5);
  EXPECT_EQ(degraded, 0);

  // Check priority 1.
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
      filterPtr(), name_buf, 1, &total, &healthy, &degraded));
  EXPECT_EQ(total, 3);
  EXPECT_EQ(healthy, 2);
  EXPECT_EQ(degraded, 1);
}

// =============================================================================
// Tests for upstream host access.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostAddressWithHost) {
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  auto address = Network::Utility::parseInternetAddressNoThrow("10.0.0.1", 8080);
  EXPECT_CALL(*host, address()).WillRepeatedly(testing::Return(address));
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillRepeatedly(testing::Return(host));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_TRUE(result);
  EXPECT_EQ("10.0.0.1", absl::string_view(address_out.ptr, address_out.length));
  EXPECT_EQ(8080, port_out);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostAddressNoHost) {
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillOnce(testing::Return(nullptr));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostAddressNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_address(
      static_cast<void*>(filter.get()), &address_out, &port_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostAddressNonIpAddress) {
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  Network::Address::InstanceConstSharedPtr pipe =
      *Network::Address::PipeInstance::create("/tmp/upstream.sock");
  EXPECT_CALL(*host, address()).WillRepeatedly(testing::Return(pipe));
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillRepeatedly(testing::Return(host));

  envoy_dynamic_module_type_envoy_buffer address_out = {nullptr, 0};
  uint32_t port_out = 0;
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_address(
      filterPtr(), &address_out, &port_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, address_out.ptr);
  EXPECT_EQ(0, port_out);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostHostnameWithHost) {
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  std::string hostname = "backend.example.com";
  EXPECT_CALL(*host, hostname()).WillRepeatedly(testing::ReturnRef(hostname));
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillRepeatedly(testing::Return(host));

  envoy_dynamic_module_type_envoy_buffer hostname_out = {nullptr, 0};
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
      filterPtr(), &hostname_out);

  EXPECT_TRUE(result);
  EXPECT_EQ(hostname, absl::string_view(hostname_out.ptr, hostname_out.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostHostnameNoHost) {
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillOnce(testing::Return(nullptr));

  envoy_dynamic_module_type_envoy_buffer hostname_out = {nullptr, 0};
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
      filterPtr(), &hostname_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, hostname_out.ptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostHostnameEmpty) {
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  std::string empty_hostname;
  EXPECT_CALL(*host, hostname()).WillRepeatedly(testing::ReturnRef(empty_hostname));
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillRepeatedly(testing::Return(host));

  envoy_dynamic_module_type_envoy_buffer hostname_out = {nullptr, 0};
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
      filterPtr(), &hostname_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, hostname_out.ptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostHostnameNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  envoy_dynamic_module_type_envoy_buffer hostname_out = {nullptr, 0};
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
      static_cast<void*>(filter.get()), &hostname_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, hostname_out.ptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostClusterWithHost) {
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  NiceMock<Upstream::MockClusterInfo> cluster_info;
  std::string cluster_name = "my_backend_cluster";
  EXPECT_CALL(cluster_info, name()).WillRepeatedly(testing::ReturnRef(cluster_name));
  EXPECT_CALL(*host, cluster()).WillRepeatedly(testing::ReturnRef(cluster_info));
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillRepeatedly(testing::Return(host));

  envoy_dynamic_module_type_envoy_buffer cluster_name_out = {nullptr, 0};
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_cluster(
      filterPtr(), &cluster_name_out);

  EXPECT_TRUE(result);
  EXPECT_EQ(cluster_name, absl::string_view(cluster_name_out.ptr, cluster_name_out.length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostClusterNoHost) {
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillOnce(testing::Return(nullptr));

  envoy_dynamic_module_type_envoy_buffer cluster_name_out = {nullptr, 0};
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_cluster(
      filterPtr(), &cluster_name_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, cluster_name_out.ptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamHostClusterNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  envoy_dynamic_module_type_envoy_buffer cluster_name_out = {nullptr, 0};
  bool result = envoy_dynamic_module_callback_network_filter_get_upstream_host_cluster(
      static_cast<void*>(filter.get()), &cluster_name_out);

  EXPECT_FALSE(result);
  EXPECT_EQ(nullptr, cluster_name_out.ptr);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, HasUpstreamHostTrue) {
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillOnce(testing::Return(host));

  bool result = envoy_dynamic_module_callback_network_filter_has_upstream_host(filterPtr());
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, HasUpstreamHostFalse) {
  EXPECT_CALL(read_callbacks_, upstreamHost()).WillOnce(testing::Return(nullptr));

  bool result = envoy_dynamic_module_callback_network_filter_has_upstream_host(filterPtr());
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, HasUpstreamHostNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  bool result = envoy_dynamic_module_callback_network_filter_has_upstream_host(
      static_cast<void*>(filter.get()));
  EXPECT_FALSE(result);
}

// =============================================================================
// Tests for get_upstream_connection_id.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamConnectionId) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  upstream_info->setUpstreamConnectionId(54321);
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));
  EXPECT_CALL(connection_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  EXPECT_EQ(54321,
            envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamConnectionIdMissing) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  auto upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(upstream_info));
  EXPECT_CALL(connection_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  EXPECT_EQ(0,
            envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamConnectionIdNoUpstreamInfo) {
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  EXPECT_CALL(stream_info, upstreamInfo()).WillRepeatedly(testing::Return(nullptr));
  EXPECT_CALL(connection_, streamInfo()).WillRepeatedly(testing::ReturnRef(stream_info));

  EXPECT_EQ(0,
            envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetUpstreamConnectionIdNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);

  EXPECT_EQ(0, envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(
                   static_cast<void*>(filter.get())));
}

// =============================================================================
// Tests for the stream info reporting callbacks.
// =============================================================================

// Reports made before the filter sees the new connection leave the connection untouched.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ReportingIgnoredBeforeNewConnection) {
  EXPECT_CALL(connection_, streamInfo()).Times(0);
  EXPECT_CALL(read_callbacks_, upstreamHost(testing::_)).Times(0);
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(testing::_)).Times(0);

  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"10.1.2.3", 8}, 5432));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_cluster(filterPtr(),
                                                                                 {"compute", 7}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
      filterPtr(), {"10.1.2.4", 8}, 41000));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
      filterPtr(), {"refused", 7}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(
      filterPtr(), {"idle", 4}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_detected_close_type(
      filterPtr(), envoy_dynamic_module_type_detected_close_type_RemoteReset));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_request_attempt_count(
      filterPtr(), 2));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_record_upstream_timing(
      filterPtr(), envoy_dynamic_module_type_upstream_timing_event_ConnectStart));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(filterPtr(), 1, 2));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_downstream_wire_bytes(filterPtr(), 3, 4));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_response_flag(
      filterPtr(), envoy_dynamic_module_type_response_flag_UpstreamConnectionFailure));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), {"retried", 7}));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_flush_access_log(
      filterPtr(), envoy_dynamic_module_type_access_log_type_TcpUpstreamConnected));
}

// A buffer with a null pointer and a non-zero length is rejected before it is read.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ReportingRejectsInvalidBuffers) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{"compute"}))
      .WillOnce(testing::Return(&cluster));
  connection_.stream_info_.upstream_info_ = nullptr;
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  const envoy_dynamic_module_type_module_buffer invalid_buffer{nullptr, 1};
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), invalid_buffer, {"10.1.2.3", 8}, 5432));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, invalid_buffer, 5432));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_cluster(filterPtr(),
                                                                                 invalid_buffer));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
      filterPtr(), invalid_buffer, 41000));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
      filterPtr(), invalid_buffer));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(
      filterPtr(), invalid_buffer));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), invalid_buffer));
  EXPECT_EQ(nullptr, read_callbacks_.upstreamHost());
  EXPECT_EQ(nullptr, connection_.stream_info_.upstream_info_);
  EXPECT_EQ("", connection_.stream_info_.customFlags());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamHostNotInCluster) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{"compute"}))
      .Times(2)
      .WillRepeatedly(testing::Return(&cluster));
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"10.1.2.3", 8}, 5432));
  const Upstream::HostDescriptionConstSharedPtr host = read_callbacks_.upstreamHost();
  ASSERT_NE(nullptr, host);
  EXPECT_EQ("10.1.2.3:5432", host->address()->asString());
  EXPECT_EQ("", host->hostname());
  EXPECT_EQ(cluster.cluster_.info_.get(), &host->cluster());
  EXPECT_EQ(host, connection_.stream_info_.upstreamInfo()->upstreamHost());
  EXPECT_EQ("10.1.2.3:5432",
            connection_.stream_info_.upstreamInfo()->upstreamRemoteAddress()->asString());
  EXPECT_EQ(cluster.cluster_.info_, connection_.stream_info_.upstream_cluster_info_);
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_has_upstream_host(filterPtr()));

  // An IPv6 address is given without brackets, and each host is an attempt.
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"::1", 3}, 5432));
  EXPECT_EQ("[::1]:5432", read_callbacks_.upstreamHost()->address()->asString());
  EXPECT_THAT(connection_.stream_info_.upstreamInfo()->upstreamHostsAttempted(),
              testing::ElementsAre(host, read_callbacks_.upstreamHost()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamHostCreatesUpstreamInfo) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{"compute"}))
      .WillOnce(testing::Return(&cluster));
  connection_.stream_info_.upstream_info_ = nullptr;
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"10.1.2.3", 8}, 5432));
  ASSERT_NE(nullptr, connection_.stream_info_.upstream_info_);
  EXPECT_EQ(read_callbacks_.upstreamHost(),
            connection_.stream_info_.upstream_info_->upstreamHost());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamHostReusesClusterMember) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  auto member = std::make_shared<NiceMock<Upstream::MockHost>>();
  const std::string member_hostname = "compute-0";
  ON_CALL(*member, hostname()).WillByDefault(testing::ReturnRef(member_hostname));
  // A logical host that moved keeps the map key of the address it was added with, and the
  // connection keeps the address that the module reported.
  ON_CALL(*member, address())
      .WillByDefault(
          testing::Return(Network::Utility::parseInternetAddressNoThrow("10.9.8.7", 5432)));
  auto hosts = std::make_shared<Upstream::HostMap>();
  hosts->emplace("10.1.2.3:5432", member);
  cluster.cluster_.priority_set_.cross_priority_host_map_ =
      std::make_shared<Upstream::FlatHostLookupMap>(hosts);
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{"compute"}))
      .WillOnce(testing::Return(&cluster));
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"10.1.2.3", 8}, 5432));
  envoy_dynamic_module_type_envoy_buffer hostname_out = {nullptr, 0};
  ASSERT_TRUE(envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
      filterPtr(), &hostname_out));
  EXPECT_EQ(member_hostname, absl::string_view(hostname_out.ptr, hostname_out.length));
  EXPECT_EQ("10.1.2.3:5432", read_callbacks_.upstreamHost()->address()->asString());
  EXPECT_EQ("10.1.2.3:5432",
            connection_.stream_info_.upstreamInfo()->upstreamHost()->address()->asString());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamHostRejectsInvalidArguments) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  ON_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{"compute"}))
      .WillByDefault(testing::Return(&cluster));
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"missing", 7}, {"10.1.2.3", 8}, 5432));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"compute-0", 9}, 5432));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"[::1]", 5}, 5432));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_host(
      filterPtr(), {"compute", 7}, {"10.1.2.3", 8}, 65536));
  EXPECT_EQ(nullptr, read_callbacks_.upstreamHost());
  EXPECT_EQ(nullptr, connection_.stream_info_.upstream_cluster_info_);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamCluster) {
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  ON_CALL(cluster_manager_, getThreadLocalCluster(absl::string_view{"compute"}))
      .WillByDefault(testing::Return(&cluster));
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_cluster(filterPtr(),
                                                                                 {"missing", 7}));
  EXPECT_EQ(nullptr, connection_.stream_info_.upstream_cluster_info_);
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_cluster(filterPtr(),
                                                                                {"compute", 7}));
  EXPECT_EQ(cluster.cluster_.info_, connection_.stream_info_.upstream_cluster_info_);
  EXPECT_EQ(nullptr, read_callbacks_.upstreamHost());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamLocalAddress) {
  connection_.stream_info_.upstream_info_ = nullptr;
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
      filterPtr(), {"compute-0", 9}, 41000));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
      filterPtr(), {"10.1.2.4", 8}, 65536));
  EXPECT_EQ(nullptr, connection_.stream_info_.upstream_info_);
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
      filterPtr(), {"10.1.2.4", 8}, 65535));
  ASSERT_NE(nullptr, connection_.stream_info_.upstream_info_);
  EXPECT_EQ("10.1.2.4:65535",
            connection_.stream_info_.upstream_info_->upstreamLocalAddress()->asString());
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
      filterPtr(), {"::1", 3}, 41000));
  EXPECT_EQ("[::1]:41000",
            connection_.stream_info_.upstream_info_->upstreamLocalAddress()->asString());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamFailureAndCloseReasons) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
      filterPtr(), {"connection refused", 18}));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(
      filterPtr(), {"idle timeout", 12}));
  EXPECT_EQ("connection refused",
            connection_.stream_info_.upstreamInfo()->upstreamTransportFailureReason());
  EXPECT_EQ("idle timeout", connection_.stream_info_.upstreamInfo()->upstreamLocalCloseReason());
  // An empty reason may come with a null pointer.
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
      filterPtr(), {nullptr, 0}));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(
      filterPtr(), {nullptr, 0}));
  EXPECT_EQ("", connection_.stream_info_.upstreamInfo()->upstreamTransportFailureReason());
  EXPECT_EQ("", connection_.stream_info_.upstreamInfo()->upstreamLocalCloseReason());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamDetectedCloseType) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  for (const auto& [close_type, detected_close_type] : std::vector<
           std::pair<envoy_dynamic_module_type_detected_close_type, StreamInfo::DetectedCloseType>>{
           {envoy_dynamic_module_type_detected_close_type_Normal,
            StreamInfo::DetectedCloseType::Normal},
           {envoy_dynamic_module_type_detected_close_type_LocalReset,
            StreamInfo::DetectedCloseType::LocalReset},
           {envoy_dynamic_module_type_detected_close_type_RemoteReset,
            StreamInfo::DetectedCloseType::RemoteReset}}) {
    SCOPED_TRACE(static_cast<int>(close_type));
    EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_detected_close_type(
        filterPtr(), close_type));
    EXPECT_EQ(detected_close_type,
              connection_.stream_info_.upstreamInfo()->upstreamDetectedCloseType());
  }
  // A value past the last close type is rejected and leaves the close type unchanged.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_upstream_detected_close_type(
      filterPtr(), static_cast<envoy_dynamic_module_type_detected_close_type>(
                       envoy_dynamic_module_type_detected_close_type_RemoteReset + 1)));
  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset,
            connection_.stream_info_.upstreamInfo()->upstreamDetectedCloseType());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetUpstreamRequestAttemptCount) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_upstream_request_attempt_count(
      filterPtr(), 3));
  EXPECT_EQ(3U, connection_.stream_info_.attemptCount().value());
}

// Each event records the time of the worker, and a later record replaces the earlier one.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, RecordUpstreamTiming) {
  connection_.stream_info_.upstream_info_ = nullptr;
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());
  // An unknown event is rejected without creating the upstream info.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_record_upstream_timing(
      filterPtr(), static_cast<envoy_dynamic_module_type_upstream_timing_event>(
                       envoy_dynamic_module_type_upstream_timing_event_LastByteReceived + 1)));
  EXPECT_EQ(nullptr, connection_.stream_info_.upstream_info_);

  auto upstream_info = std::make_shared<StreamInfo::UpstreamInfoImpl>();
  connection_.stream_info_.upstream_info_ = upstream_info;
  StreamInfo::UpstreamTiming& timing = upstream_info->upstreamTiming();
  for (const auto& [event, time] :
       std::vector<std::pair<envoy_dynamic_module_type_upstream_timing_event,
                             std::optional<MonotonicTime>*>>{
           {envoy_dynamic_module_type_upstream_timing_event_ConnectStart,
            &timing.upstream_connect_start_},
           {envoy_dynamic_module_type_upstream_timing_event_ConnectComplete,
            &timing.upstream_connect_complete_},
           {envoy_dynamic_module_type_upstream_timing_event_HandshakeComplete,
            &timing.upstream_handshake_complete_},
           {envoy_dynamic_module_type_upstream_timing_event_FirstByteSent,
            &timing.first_upstream_tx_byte_sent_},
           {envoy_dynamic_module_type_upstream_timing_event_LastByteSent,
            &timing.last_upstream_tx_byte_sent_},
           {envoy_dynamic_module_type_upstream_timing_event_FirstByteReceived,
            &timing.first_upstream_rx_byte_received_},
           {envoy_dynamic_module_type_upstream_timing_event_LastByteReceived,
            &timing.last_upstream_rx_byte_received_}}) {
    SCOPED_TRACE(static_cast<int>(event));
    EXPECT_TRUE(
        envoy_dynamic_module_callback_network_filter_record_upstream_timing(filterPtr(), event));
    EXPECT_EQ(simTime().monotonicTime(), *time);
    simTime().advanceTimeWait(std::chrono::seconds(1));
    EXPECT_TRUE(
        envoy_dynamic_module_callback_network_filter_record_upstream_timing(filterPtr(), event));
    EXPECT_EQ(simTime().monotonicTime(), *time);
  }
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, AddUpstreamWireBytes) {
  auto upstream_bytes_meter = std::make_shared<StreamInfo::BytesMeter>();
  connection_.stream_info_.upstream_bytes_meter_ = upstream_bytes_meter;
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(filterPtr(), 10, 20));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(filterPtr(), 1, 2));
  EXPECT_EQ(11, upstream_bytes_meter->wireBytesReceived());
  EXPECT_EQ(22, upstream_bytes_meter->wireBytesSent());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, AddUpstreamWireBytesWithoutMeter) {
  connection_.stream_info_.upstream_bytes_meter_ = nullptr;
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(filterPtr(), 10, 20));
  EXPECT_EQ(nullptr, connection_.stream_info_.upstream_bytes_meter_);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, AddDownstreamWireBytesCreatesMeter) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_add_downstream_wire_bytes(filterPtr(), 10, 20));
  const StreamInfo::BytesMeterSharedPtr downstream_bytes_meter =
      connection_.stream_info_.downstream_bytes_meter_;
  ASSERT_NE(nullptr, downstream_bytes_meter);
  // A later report adds to the same meter.
  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_add_downstream_wire_bytes(filterPtr(), 1, 2));
  EXPECT_EQ(downstream_bytes_meter, connection_.stream_info_.downstream_bytes_meter_);
  EXPECT_EQ(11, downstream_bytes_meter->wireBytesReceived());
  EXPECT_EQ(22, downstream_bytes_meter->wireBytesSent());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetResponseFlag) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_response_flag(
      filterPtr(), envoy_dynamic_module_type_response_flag_UpstreamConnectionFailure));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_set_response_flag(
      filterPtr(), envoy_dynamic_module_type_response_flag_UnconditionalDropOverload));
  // A value past the last core flag is rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_set_response_flag(
      filterPtr(), static_cast<envoy_dynamic_module_type_response_flag>(
                       StreamInfo::CoreResponseFlag::LastFlag + 1)));
  EXPECT_TRUE(connection_.stream_info_.hasResponseFlag(
      StreamInfo::CoreResponseFlag::UpstreamConnectionFailure));
  EXPECT_TRUE(connection_.stream_info_.hasResponseFlag(
      StreamInfo::CoreResponseFlag::UnconditionalDropOverload));
  EXPECT_EQ(2, connection_.stream_info_.response_flags_.size());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, AddCustomFlag) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());

  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), {"retried", 7}));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), {"slow", 4}));
  // Empty flags, flags with whitespace and the short names of response flags are rejected.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), {"", 0}));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), {"has space", 9}));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), {"new\nline", 8}));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_add_custom_flag(filterPtr(), {"UF", 2}));
  EXPECT_EQ("retried,slow", connection_.stream_info_.customFlags());
}

// =============================================================================
// Tests for the access log callbacks.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, FlushAccessLog) {
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onNewConnection());
  auto downstream_bytes_meter = std::make_shared<StreamInfo::BytesMeter>();
  connection_.stream_info_.downstream_bytes_meter_ = downstream_bytes_meter;
  // Without access logs a flush writes nothing and takes no snapshot, and the type is still
  // checked.
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_flush_access_log(
      filterPtr(), envoy_dynamic_module_type_access_log_type_TcpPeriodic));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_flush_access_log(
      filterPtr(), envoy_dynamic_module_type_access_log_type_TcpConnectionEnd));
  EXPECT_EQ(nullptr, downstream_bytes_meter->bytesAtLastDownstreamPeriodicLog());

  auto access_log = std::make_shared<testing::StrictMock<AccessLog::MockInstance>>();
  filter_config_->access_logs_ = {access_log};
  EXPECT_CALL(*access_log, log(testing::_, testing::Ref(connection_.stream_info_)))
      .WillOnce([](const Formatter::Context& log_context, const StreamInfo::StreamInfo&) {
        EXPECT_EQ(AccessLog::AccessLogType::TcpUpstreamConnected, log_context.accessLogType());
      })
      .WillOnce([&](const Formatter::Context& log_context, const StreamInfo::StreamInfo&) {
        EXPECT_EQ(AccessLog::AccessLogType::TcpPeriodic, log_context.accessLogType());
        // The TcpUpstreamConnected flush before this one took no snapshot.
        EXPECT_EQ(nullptr, downstream_bytes_meter->bytesAtLastDownstreamPeriodicLog());
      });
  // Only TcpUpstreamConnected and TcpPeriodic are flushed. The connection itself flushes
  // TcpConnectionEnd.
  for (int access_log_type = envoy_dynamic_module_type_access_log_type_NotSet;
       access_log_type <= envoy_dynamic_module_type_access_log_type_UdpSessionEnd;
       ++access_log_type) {
    SCOPED_TRACE(access_log_type);
    const bool flushed =
        access_log_type == envoy_dynamic_module_type_access_log_type_TcpUpstreamConnected ||
        access_log_type == envoy_dynamic_module_type_access_log_type_TcpPeriodic;
    EXPECT_EQ(flushed, envoy_dynamic_module_callback_network_filter_flush_access_log(
                           filterPtr(), static_cast<envoy_dynamic_module_type_access_log_type>(
                                            access_log_type)));
  }
  EXPECT_NE(nullptr, downstream_bytes_meter->bytesAtLastDownstreamPeriodicLog());
}

// =============================================================================
// Tests for StartTLS callbacks.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, StartDownstreamSecureTransportSuccess) {
  EXPECT_CALL(connection_, startSecureTransport()).WillOnce(testing::Return(true));

  bool result =
      envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport(filterPtr());
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, StartDownstreamSecureTransportFailure) {
  EXPECT_CALL(connection_, startSecureTransport()).WillOnce(testing::Return(false));

  bool result =
      envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport(filterPtr());
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, StartDownstreamSecureTransportNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);

  bool result = envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport(
      static_cast<void*>(filter.get()));
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, StartUpstreamSecureTransportSuccess) {
  EXPECT_CALL(read_callbacks_, startUpstreamSecureTransport()).WillOnce(testing::Return(true));

  bool result =
      envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport(filterPtr());
  EXPECT_TRUE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, StartUpstreamSecureTransportFailure) {
  EXPECT_CALL(read_callbacks_, startUpstreamSecureTransport()).WillOnce(testing::Return(false));

  bool result =
      envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport(filterPtr());
  EXPECT_FALSE(result);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, StartUpstreamSecureTransportNullCallbacks) {
  auto filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  filter_->initializeReadFilterCallbacks(read_callbacks_);

  bool result = envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport(
      static_cast<void*>(filter.get()));
  EXPECT_FALSE(result);
}

// =============================================================================
// Tests for network filter scheduler callbacks.
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, NetworkFilterSchedulerNewDelete) {
  EXPECT_EQ(nullptr, filter_->schedulerTargetForTest());
  auto scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);
  EXPECT_NE(nullptr, filter_->schedulerTargetForTest());

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterSchedulerCreatedBeforeReadCallbacksPostsOnceCallbacksAreSet) {
  auto fresh_filter = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
  auto* scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(
      static_cast<void*>(fresh_filter.get()));
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 1);
  testing::Mock::VerifyAndClearExpectations(&worker_thread_dispatcher_);

  fresh_filter->initializeReadFilterCallbacks(read_callbacks_);
  EXPECT_CALL(worker_thread_dispatcher_, post(_));
  envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 2);

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
  fresh_filter->onEvent(Network::ConnectionEvent::LocalClose);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, NetworkFilterSchedulerCommit) {
  auto scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);

  // The dispatcher cached during `initializeReadFilterCallbacks` (in SetUp) is
  // `worker_thread_dispatcher_`.
  EXPECT_CALL(worker_thread_dispatcher_, post(_));

  envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 12345);

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, NetworkFilterConfigSchedulerNewDelete) {
  auto scheduler = envoy_dynamic_module_callback_network_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  envoy_dynamic_module_callback_network_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, NetworkFilterConfigSchedulerCommit) {
  auto scheduler = envoy_dynamic_module_callback_network_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  // Expect the callback to be posted.
  EXPECT_CALL(main_thread_dispatcher_, post(_));

  envoy_dynamic_module_callback_network_filter_config_scheduler_commit(scheduler, 54321);

  // Clean up.
  envoy_dynamic_module_callback_network_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetLoadShedPointWithoutProvider) {
  const std::string name = "some_point";
  EXPECT_EQ(nullptr, envoy_dynamic_module_callback_network_filter_config_get_load_shed_point(
                         filter_config_.get(), {name.data(), name.size()}));
}

TEST(DynamicModuleNetworkFilterConfigTest, GetLoadShedPoint) {
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("network_no_op", "c"), /*do_not_close=*/false);
  ASSERT_OK(dynamic_module);
  Stats::IsolatedStoreImpl stats;
  testing::StrictMock<Upstream::MockClusterManager> cluster_manager;
  testing::StrictMock<Event::MockDispatcher> main_thread_dispatcher;
  testing::StrictMock<Server::MockOverloadManager> overload_manager;
  auto filter_config = newDynamicModuleNetworkFilterConfig(
      "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
      cluster_manager, *stats.rootScope(), main_thread_dispatcher, overload_manager);
  ASSERT_OK(filter_config);

  testing::StrictMock<Server::MockLoadShedPoint> load_shed_point;
  EXPECT_CALL(overload_manager, getLoadShedPoint(absl::string_view("some_point")))
      .WillOnce(testing::Return(&load_shed_point));
  const std::string name = "some_point";
  EXPECT_EQ(&load_shed_point,
            envoy_dynamic_module_callback_network_filter_config_get_load_shed_point(
                filter_config.value().get(), {name.data(), name.size()}));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, NetworkFilterSchedulerCommitInvokesOnScheduled) {
  auto scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);

  // Capture the posted callback and invoke it to verify onScheduled is called.
  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 789);

  // Invoke the captured callback to simulate the dispatcher running the event.
  // This should call filter_->onScheduled(789), which invokes the module's on_scheduled hook.
  // Since the no_op module's on_scheduled is a no-op, we just verify it doesn't crash.
  captured_cb();

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterConfigSchedulerCommitInvokesOnScheduled) {
  auto scheduler = envoy_dynamic_module_callback_network_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  // Capture the posted callback and invoke it to verify onScheduled is called.
  Event::PostCb captured_cb;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_network_filter_config_scheduler_commit(scheduler, 999);

  // Invoke the captured callback to simulate the dispatcher running the event.
  // This should call filter_config_->onScheduled(999), which invokes the module's
  // on_config_scheduled hook. Since the no_op module's hook is a no-op, we just verify it doesn't
  // crash.
  captured_cb();

  // Clean up.
  envoy_dynamic_module_callback_network_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterSchedulerCommitAfterFilterDestroyedDoesNotCrash) {
  auto scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());
  EXPECT_NE(nullptr, scheduler);

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 123);

  // The pending event does not keep the filter alive, and is dropped when it runs.
  std::weak_ptr<DynamicModuleNetworkFilter> weak_filter = filter_;
  filter_.reset();
  EXPECT_TRUE(weak_filter.expired());
  captured_cb();

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterSchedulerDoesNotExtendFilterLifetime) {
  auto* scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());
  std::weak_ptr<DynamicModuleNetworkFilter> weak_filter = filter_;

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });
  std::thread module_thread(
      [&]() { envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 7); });
  module_thread.join();
  ASSERT_TRUE(captured_cb);

  // The filter is destroyed on this thread as soon as its last reference is dropped.
  filter_.reset();
  EXPECT_TRUE(weak_filter.expired());

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 8);
  captured_cb();

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, NetworkFilterSchedulerCommitRacesFilterTeardown) {
  auto* scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());

  absl::Mutex mutex;
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillRepeatedly([&](Event::PostCb cb) {
    absl::MutexLock lock(mutex);
    posted.push_back(std::move(cb));
  });
  std::atomic<bool> started{false};
  std::thread module_thread([&]() {
    for (uint64_t i = 0; i < 1000; ++i) {
      envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, i);
      started.store(true);
    }
  });
  while (!started.load()) {
  }
  filter_.reset();
  module_thread.join();
  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);

  // Every event posted before the teardown is dropped when it runs.
  absl::MutexLock lock(mutex);
  for (Event::PostCb& cb : posted) {
    cb();
  }
}

// Verifies `commit()` from a foreign thread before destroy posts via the cached dispatcher.
// Run under `--config=tsan` to confirm no data race on `read_callbacks_`.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterSchedulerCommitFromForeignThreadBeforeDestroyPosts) {
  auto* scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  Event::PostCb captured_cb;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  std::thread foreign(
      [&]() { envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 42); });
  foreign.join();

  ASSERT_TRUE(captured_cb);
  captured_cb();

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
}

// Verifies `commit()` from a foreign thread after the filter is destroyed is a safe no-op.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterSchedulerCommitFromForeignThreadAfterDestroyIsNoOp) {
  auto* scheduler = envoy_dynamic_module_callback_network_filter_scheduler_new(filterPtr());
  ASSERT_NE(nullptr, scheduler);

  filter_.reset();

  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);

  std::thread foreign(
      [&]() { envoy_dynamic_module_callback_network_filter_scheduler_commit(scheduler, 999); });
  foreign.join();

  envoy_dynamic_module_callback_network_filter_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterConfigSchedulerCommitAfterConfigDestroyedDoesNotCrash) {
  auto scheduler = envoy_dynamic_module_callback_network_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  EXPECT_NE(nullptr, scheduler);

  // Capture the posted callback.
  Event::PostCb captured_cb;
  EXPECT_CALL(main_thread_dispatcher_, post(_)).WillOnce([&](Event::PostCb cb) {
    captured_cb = std::move(cb);
  });

  envoy_dynamic_module_callback_network_filter_config_scheduler_commit(scheduler, 456);

  // The pending event does not keep the config alive, and is dropped when it runs.
  std::weak_ptr<DynamicModuleNetworkFilterConfig> weak_config = filter_config_;
  filter_.reset();
  filter_config_.reset();
  EXPECT_TRUE(weak_config.expired());
  captured_cb();

  // Clean up.
  envoy_dynamic_module_callback_network_filter_config_scheduler_delete(scheduler);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       NetworkFilterConfigSchedulerCommitAfterConfigDestroyedDoesNotPost) {
  auto* scheduler = envoy_dynamic_module_callback_network_filter_config_scheduler_new(
      static_cast<void*>(filter_config_.get()));
  filter_.reset();
  filter_config_.reset();

  EXPECT_CALL(main_thread_dispatcher_, post(_)).Times(0);
  envoy_dynamic_module_callback_network_filter_config_scheduler_commit(scheduler, 1);

  envoy_dynamic_module_callback_network_filter_config_scheduler_delete(scheduler);
}

// =============================================================================
// Misc ABI Callback Tests
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetWorkerIndex) {
  uint32_t worker_index =
      envoy_dynamic_module_callback_network_filter_get_worker_index(filterPtr());
  EXPECT_EQ(0u, worker_index);
}

// =============================================================================
// Connection State and Flow Control Callback Tests
// =============================================================================

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetConnectionState) {
  EXPECT_CALL(connection_, state())
      .WillOnce(testing::Return(Network::Connection::State::Open))
      .WillOnce(testing::Return(Network::Connection::State::Closing))
      .WillOnce(testing::Return(Network::Connection::State::Closed));

  EXPECT_EQ(envoy_dynamic_module_type_network_connection_state_Open,
            envoy_dynamic_module_callback_network_filter_get_connection_state(filterPtr()));
  EXPECT_EQ(envoy_dynamic_module_type_network_connection_state_Closing,
            envoy_dynamic_module_callback_network_filter_get_connection_state(filterPtr()));
  EXPECT_EQ(envoy_dynamic_module_type_network_connection_state_Closed,
            envoy_dynamic_module_callback_network_filter_get_connection_state(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ReadDisable) {
  EXPECT_CALL(connection_, readDisable(true))
      .WillOnce(
          testing::Return(Network::Connection::ReadDisableStatus::TransitionedToReadDisabled));
  EXPECT_CALL(connection_, readDisable(false))
      .WillOnce(testing::Return(Network::Connection::ReadDisableStatus::TransitionedToReadEnabled));

  auto status = envoy_dynamic_module_callback_network_filter_read_disable(filterPtr(), true);
  EXPECT_EQ(envoy_dynamic_module_type_network_read_disable_status_TransitionedToReadDisabled,
            status);

  status = envoy_dynamic_module_callback_network_filter_read_disable(filterPtr(), false);
  EXPECT_EQ(envoy_dynamic_module_type_network_read_disable_status_TransitionedToReadEnabled,
            status);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ReadDisableStillDisabled) {
  EXPECT_CALL(connection_, readDisable(true))
      .WillOnce(testing::Return(Network::Connection::ReadDisableStatus::StillReadDisabled));

  auto status = envoy_dynamic_module_callback_network_filter_read_disable(filterPtr(), true);
  EXPECT_EQ(envoy_dynamic_module_type_network_read_disable_status_StillReadDisabled, status);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ReadEnabled) {
  EXPECT_CALL(connection_, readEnabled())
      .WillOnce(testing::Return(true))
      .WillOnce(testing::Return(false));

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_read_enabled(filterPtr()));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_read_enabled(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, IsHalfCloseEnabled) {
  EXPECT_CALL(connection_, isHalfCloseEnabled())
      .WillOnce(testing::Return(true))
      .WillOnce(testing::Return(false));

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_is_half_close_enabled(filterPtr()));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_is_half_close_enabled(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, EnableHalfClose) {
  EXPECT_CALL(connection_, enableHalfClose(true));
  EXPECT_CALL(connection_, enableHalfClose(false));

  envoy_dynamic_module_callback_network_filter_enable_half_close(filterPtr(), true);
  envoy_dynamic_module_callback_network_filter_enable_half_close(filterPtr(), false);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetBufferLimit) {
  EXPECT_CALL(connection_, bufferLimit()).WillOnce(testing::Return(65536));

  uint32_t limit = envoy_dynamic_module_callback_network_filter_get_buffer_limit(filterPtr());
  EXPECT_EQ(65536u, limit);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, SetBufferLimits) {
  EXPECT_CALL(connection_, setBufferLimits(32768));

  envoy_dynamic_module_callback_network_filter_set_buffer_limits(filterPtr(), 32768);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetConnectionWriteBufferLength) {
  EXPECT_CALL(connection_, writeBufferLength())
      .WillOnce(testing::Return(std::optional<uint64_t>(7)))
      .WillOnce(testing::Return(std::nullopt));

  uint64_t length = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length(
      filterPtr(), &length));
  EXPECT_EQ(7u, length);
  // A connection that doesn't report it, such as QUIC.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length(
      filterPtr(), &length));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteBufferDrainedEventsFollowTheBufferLength) {
  filter_config_->on_network_filter_write_buffer_drained_ = testOnWriteBufferDrained;
  g_write_buffer_drained_calls = 0;
  std::optional<uint64_t> buffered = 0;
  ON_CALL(connection_, writeBufferLength()).WillByDefault(testing::ReturnPointee(&buffered));
  Network::Connection::BytesSentCb bytes_sent;
  // Enabling twice registers one bytes-sent callback and creates one delivery callback.
  auto* drained_cb = new NiceMock<Event::MockSchedulableCallback>(&worker_thread_dispatcher_);
  EXPECT_CALL(connection_, addBytesSentCallback(testing::_))
      .WillOnce(testing::SaveArg<0>(&bytes_sent));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
  EXPECT_TRUE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
  EXPECT_CALL(worker_thread_dispatcher_, post(testing::_)).Times(0);

  // A write that leaves bytes behind schedules nothing.
  buffered = 5;
  EXPECT_CALL(*drained_cb, scheduleCallbackCurrentIteration()).Times(0);
  EXPECT_TRUE(bytes_sent(10));
  testing::Mock::VerifyAndClearExpectations(drained_cb);
  // Writes that empty the buffer schedule the delivery, and the event waits for it to run.
  buffered = 0;
  EXPECT_TRUE(bytes_sent(5));
  EXPECT_TRUE(bytes_sent(1));
  EXPECT_EQ(0u, g_write_buffer_drained_calls);
  drained_cb->invokeCallback();
  EXPECT_EQ(1u, g_write_buffer_drained_calls);
  // The next write that empties the buffer schedules it again.
  EXPECT_TRUE(bytes_sent(2));
  drained_cb->invokeCallback();
  EXPECT_EQ(2u, g_write_buffer_drained_calls);

  // Once the filter is gone, the bytes-sent callback unregisters itself.
  filter_.reset();
  EXPECT_FALSE(bytes_sent(5));
  EXPECT_EQ(2u, g_write_buffer_drained_calls);
}

// A write buffer drained event raised by a flush inside a module hook reaches the module only after
// that hook returns.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       WriteBufferDrainedEventWaitsForTheHookThatFlushed) {
  filter_config_->on_network_filter_write_buffer_drained_ = testOnWriteBufferDrained;
  filter_config_->on_network_filter_read_ = testOnReadThatFlushes;
  g_write_buffer_drained_calls = 0;
  g_write_buffer_drained_calls_during_read = 0;
  ON_CALL(connection_, writeBufferLength())
      .WillByDefault(testing::Return(std::optional<uint64_t>(0)));
  Network::Connection::BytesSentCb bytes_sent;
  auto* drained_cb = new NiceMock<Event::MockSchedulableCallback>(&worker_thread_dispatcher_);
  EXPECT_CALL(connection_, addBytesSentCallback(testing::_))
      .WillOnce(testing::SaveArg<0>(&bytes_sent));
  ASSERT_TRUE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
  g_bytes_sent_during_read = &bytes_sent;

  Buffer::OwnedImpl data("query");
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(data, false));
  g_bytes_sent_during_read = nullptr;
  EXPECT_EQ(0u, g_write_buffer_drained_calls_during_read);
  EXPECT_EQ(0u, g_write_buffer_drained_calls);
  ASSERT_TRUE(drained_cb->enabled_);
  drained_cb->invokeCallback();
  EXPECT_EQ(1u, g_write_buffer_drained_calls);
}

// The scheduled delivery checks the connection again, since it can change before it runs.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest,
       WriteBufferDrainedEventRechecksTheConnectionWhenDelivered) {
  filter_config_->on_network_filter_write_buffer_drained_ = testOnWriteBufferDrained;
  g_write_buffer_drained_calls = 0;
  std::optional<uint64_t> buffered = 0;
  ON_CALL(connection_, writeBufferLength()).WillByDefault(testing::ReturnPointee(&buffered));
  Network::Connection::BytesSentCb bytes_sent;
  auto* drained_cb = new NiceMock<Event::MockSchedulableCallback>(&worker_thread_dispatcher_);
  EXPECT_CALL(connection_, addBytesSentCallback(testing::_))
      .WillOnce(testing::SaveArg<0>(&bytes_sent));
  ASSERT_TRUE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
  // Empties the buffer, then changes the connection before the scheduled delivery runs. The mock
  // connection raises no close event, so only the check at delivery holds the event back.
  const auto deliver_after = [&](const std::function<void()>& change) {
    buffered = 0;
    EXPECT_TRUE(bytes_sent(1));
    ASSERT_TRUE(drained_cb->enabled_);
    change();
    drained_cb->invokeCallback();
  };

  deliver_after([&] { buffered = 4; });
  EXPECT_EQ(0u, g_write_buffer_drained_calls);
  deliver_after([&] { connection_.state_ = Network::Connection::State::Closing; });
  EXPECT_EQ(0u, g_write_buffer_drained_calls);
  deliver_after([&] {
    connection_.state_ = Network::Connection::State::Closed;
    buffered = std::nullopt;
  });
  EXPECT_EQ(0u, g_write_buffer_drained_calls);
  connection_.state_ = Network::Connection::State::Open;
  deliver_after([] {});
  EXPECT_EQ(1u, g_write_buffer_drained_calls);

  // One direction ending still lets the event through; both ending holds it back.
  Buffer::OwnedImpl empty;
  deliver_after([&] { filter_->onData(empty, true); });
  EXPECT_EQ(2u, g_write_buffer_drained_calls);
  deliver_after([&] { filter_->onWrite(empty, true); });
  EXPECT_EQ(2u, g_write_buffer_drained_calls);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteBufferDrainedEventDroppedWithTheFilter) {
  filter_config_->on_network_filter_write_buffer_drained_ = testOnWriteBufferDrained;
  g_write_buffer_drained_calls = 0;
  ON_CALL(connection_, writeBufferLength())
      .WillByDefault(testing::Return(std::optional<uint64_t>(0)));
  Network::Connection::BytesSentCb bytes_sent;
  testing::MockFunction<void()> drained_cb_destroyed;
  auto* drained_cb = new NiceMock<Event::MockSchedulableCallback>(&worker_thread_dispatcher_,
                                                                  &drained_cb_destroyed);
  EXPECT_CALL(connection_, addBytesSentCallback(testing::_))
      .WillOnce(testing::SaveArg<0>(&bytes_sent));
  ASSERT_TRUE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
  EXPECT_TRUE(bytes_sent(1));
  ASSERT_TRUE(drained_cb->enabled_);

  // The filter owns the scheduled delivery, so it goes with the filter.
  EXPECT_CALL(drained_cb_destroyed, Call());
  filter_.reset();
  EXPECT_EQ(0u, g_write_buffer_drained_calls);
}

// Closing the connection cancels a scheduled delivery, and later writes schedule nothing.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteBufferDrainedEventCancelledOnClose) {
  filter_config_->on_network_filter_write_buffer_drained_ = testOnWriteBufferDrained;
  g_write_buffer_drained_calls = 0;
  ON_CALL(connection_, writeBufferLength())
      .WillByDefault(testing::Return(std::optional<uint64_t>(0)));
  Network::Connection::BytesSentCb bytes_sent;
  testing::MockFunction<void()> drained_cb_destroyed;
  auto* drained_cb = new NiceMock<Event::MockSchedulableCallback>(&worker_thread_dispatcher_,
                                                                  &drained_cb_destroyed);
  EXPECT_CALL(connection_, addBytesSentCallback(testing::_))
      .WillOnce(testing::SaveArg<0>(&bytes_sent));
  ASSERT_TRUE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
  EXPECT_TRUE(bytes_sent(1));
  ASSERT_TRUE(drained_cb->enabled_);

  EXPECT_CALL(drained_cb_destroyed, Call());
  filter_->onEvent(Network::ConnectionEvent::RemoteClose);
  testing::Mock::VerifyAndClearExpectations(&drained_cb_destroyed);
  EXPECT_TRUE(bytes_sent(1));
  EXPECT_EQ(0u, g_write_buffer_drained_calls);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteBufferCallbacksNeedTheConnection) {
  filter_->setCallbacksForTest(nullptr);
  uint64_t length = 0;
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length(
      filterPtr(), &length));
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
  filter_->setCallbacksForTest(&read_callbacks_);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, WriteBufferDrainedEventsNeedAReportedLength) {
  EXPECT_CALL(connection_, writeBufferLength()).WillOnce(testing::Return(std::nullopt));
  EXPECT_CALL(connection_, addBytesSentCallback(testing::_)).Times(0);
  EXPECT_FALSE(
      envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(filterPtr()));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, OnWriteBufferDrainedInvokesModuleCallback) {
  // A module that doesn't implement the event is fine.
  filter_config_->on_network_filter_write_buffer_drained_ = nullptr;
  filter_->onWriteBufferDrained();

  filter_config_->on_network_filter_write_buffer_drained_ = testOnWriteBufferDrained;
  g_write_buffer_drained_calls = 0;
  filter_->onWriteBufferDrained();
  EXPECT_EQ(1u, g_write_buffer_drained_calls);
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, AboveHighWatermark) {
  EXPECT_CALL(connection_, aboveHighWatermark())
      .WillOnce(testing::Return(true))
      .WillOnce(testing::Return(false));

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_above_high_watermark(filterPtr()));
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_above_high_watermark(filterPtr()));
}

// Verifies the factory auto-freezes stat creation so `define_*` returns `Frozen` after init.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, MetricsFrozenAfterInit) {
  filter_config_->stat_creation_frozen_ = true;
  envoy_dynamic_module_type_module_buffer name = {const_cast<char*>("frozen_counter"), 14};
  size_t out_id = 0;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_network_filter_config_define_counter(
                static_cast<void*>(filter_config_.get()), name, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_network_filter_config_define_gauge(
                static_cast<void*>(filter_config_.get()), name, &out_id));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Frozen,
            envoy_dynamic_module_callback_network_filter_config_define_histogram(
                static_cast<void*>(filter_config_.get()), name, &out_id));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PerFilterStatsOperateOnDefinedMetrics) {
  void* config = static_cast<void*>(filter_config_.get());

  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {const_cast<char*>("filter_counter"), 14};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_define_counter(config, counter_name,
                                                                               &counter_id));
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer gauge_name = {const_cast<char*>("filter_gauge"), 12};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_define_gauge(config, gauge_name,
                                                                             &gauge_id));
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer histogram_name = {const_cast<char*>("filter_histogram"),
                                                            16};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_define_histogram(
                config, histogram_name, &histogram_id));

  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_network_filter_increment_counter(filterPtr(), counter_id, 7));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_set_gauge(filterPtr(), gauge_id, 100));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_network_filter_increment_gauge(filterPtr(), gauge_id, 10));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_decrement_gauge(filterPtr(), gauge_id, 5));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_record_histogram_value(filterPtr(),
                                                                                histogram_id, 42));

  EXPECT_EQ(7, stats_.counterFromString("dynamicmodulescustom.filter_counter").value());
  EXPECT_EQ(105, stats_
                     .gaugeFromString("dynamicmodulescustom.filter_gauge",
                                      Stats::Gauge::ImportMode::Accumulate)
                     .value());
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, PerFilterStatsReturnMetricNotFoundForUnknownIds) {
  const size_t unknown_metric_id = 9999;
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_network_filter_increment_counter(filterPtr(),
                                                                           unknown_metric_id, 1));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_MetricNotFound,
      envoy_dynamic_module_callback_network_filter_set_gauge(filterPtr(), unknown_metric_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_network_filter_increment_gauge(filterPtr(),
                                                                         unknown_metric_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_network_filter_decrement_gauge(filterPtr(),
                                                                         unknown_metric_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_network_filter_record_histogram_value(
                filterPtr(), unknown_metric_id, 1));
}

// Verifies metrics can be operated from the filter config context (outside the connection
// lifecycle), mirroring the per-filter operate callbacks.
TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, ConfigStatsOperate) {
  void* config = static_cast<void*>(filter_config_.get());

  size_t counter_id = 0;
  envoy_dynamic_module_type_module_buffer counter_name = {const_cast<char*>("cfg_counter"), 11};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_define_counter(config, counter_name,
                                                                               &counter_id));
  size_t gauge_id = 0;
  envoy_dynamic_module_type_module_buffer gauge_name = {const_cast<char*>("cfg_gauge"), 9};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_define_gauge(config, gauge_name,
                                                                             &gauge_id));
  size_t histogram_id = 0;
  envoy_dynamic_module_type_module_buffer histogram_name = {const_cast<char*>("cfg_histogram"), 13};
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_define_histogram(
                config, histogram_name, &histogram_id));

  // Operate the metrics from the config context.
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_network_filter_config_increment_counter(config, counter_id, 7));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_network_filter_config_increment_gauge(config, gauge_id, 10));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_Success,
      envoy_dynamic_module_callback_network_filter_config_decrement_gauge(config, gauge_id, 3));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_record_histogram_value(
                config, histogram_id, 42));

  EXPECT_EQ(7, stats_.counterFromString("dynamicmodulescustom.cfg_counter").value());
  EXPECT_EQ(
      7,
      stats_.gaugeFromString("dynamicmodulescustom.cfg_gauge", Stats::Gauge::ImportMode::Accumulate)
          .value());

  // set_gauge overrides the value.
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_Success,
            envoy_dynamic_module_callback_network_filter_config_set_gauge(config, gauge_id, 100));
  EXPECT_EQ(
      100,
      stats_.gaugeFromString("dynamicmodulescustom.cfg_gauge", Stats::Gauge::ImportMode::Accumulate)
          .value());

  // Invalid ids return MetricNotFound.
  const size_t invalid_id = 9999;
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_MetricNotFound,
      envoy_dynamic_module_callback_network_filter_config_increment_counter(config, invalid_id, 1));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_MetricNotFound,
      envoy_dynamic_module_callback_network_filter_config_increment_gauge(config, invalid_id, 1));
  EXPECT_EQ(
      envoy_dynamic_module_type_metrics_result_MetricNotFound,
      envoy_dynamic_module_callback_network_filter_config_decrement_gauge(config, invalid_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_network_filter_config_set_gauge(config, invalid_id, 1));
  EXPECT_EQ(envoy_dynamic_module_type_metrics_result_MetricNotFound,
            envoy_dynamic_module_callback_network_filter_config_record_histogram_value(
                config, invalid_id, 1));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetAttributeUpstreamRequestedServerName) {
  envoy_dynamic_module_type_envoy_buffer string_result{};
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName,
      &string_result));

  auto ssl_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  std::string sni = "network-upstream.example.com";
  ON_CALL(*ssl_info, sni()).WillByDefault(testing::ReturnRef(sni));
  connection_.stream_info_.upstream_info_->setUpstreamSslConnection(ssl_info);

  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName,
      &string_result));
  EXPECT_EQ("network-upstream.example.com",
            absl::string_view(string_result.ptr, string_result.length));
  bool bool_result = false;
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_attribute_bool(
      filterPtr(), envoy_dynamic_module_type_attribute_id_UpstreamRequestedServerName,
      &bool_result));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetAttributeInt) {
  const uint64_t response_flags = (1ULL << 1) | (1ULL << 26);
  EXPECT_CALL(connection_.stream_info_, legacyResponseFlags())
      .WillRepeatedly(testing::Return(response_flags));
  uint64_t result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_int(
      filterPtr(), envoy_dynamic_module_type_attribute_id_ResponseFlags, &result));
  EXPECT_EQ(response_flags, result);

  EXPECT_CALL(connection_.stream_info_, bytesSent()).WillRepeatedly(testing::Return(4096));
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_int(
      filterPtr(), envoy_dynamic_module_type_attribute_id_ResponseSize, &result));
  EXPECT_EQ(4096, result);

  // A request attribute that is not backed by stream info returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_attribute_int(
      filterPtr(), envoy_dynamic_module_type_attribute_id_RequestSize, &result));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetAttributeBool) {
  EXPECT_CALL(connection_.stream_info_, healthCheck()).WillRepeatedly(testing::Return(true));
  bool result = false;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_bool(
      filterPtr(), envoy_dynamic_module_type_attribute_id_HealthCheck, &result));
  EXPECT_TRUE(result);

  // An unsupported bool attribute returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_attribute_bool(
      filterPtr(), envoy_dynamic_module_type_attribute_id_RequestPath, &result));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetAttributeString) {
  const std::optional<std::string> details = "via_upstream";
  EXPECT_CALL(connection_.stream_info_, responseCodeDetails())
      .WillRepeatedly(testing::ReturnRef(details));
  envoy_dynamic_module_type_envoy_buffer result = {nullptr, 0};
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_ResponseCodeDetails, &result));
  EXPECT_EQ("via_upstream", std::string(result.ptr, result.length));

  // An int attribute requested as string returns false.
  EXPECT_FALSE(envoy_dynamic_module_callback_network_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_ResponseFlags, &result));
}

TEST_F(DynamicModuleNetworkFilterAbiCallbackTest, GetAttributeXdsListenerValues) {
  auto listener_info = std::make_shared<NiceMock<Network::MockListenerInfo>>();
  ON_CALL(*listener_info, direction())
      .WillByDefault(testing::Return(envoy::config::core::v3::INBOUND));
  connection_.stream_info_.downstream_connection_info_provider_->setListenerInfo(listener_info);
  auto filter_chain_info = std::make_shared<NiceMock<Network::MockFilterChainInfo>>();
  filter_chain_info->filter_chain_name_ = "network_filter_chain";
  connection_.stream_info_.downstream_connection_info_provider_->setFilterChainInfo(
      filter_chain_info);

  uint64_t int_result = 0;
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_int(
      filterPtr(), envoy_dynamic_module_type_attribute_id_XdsListenerDirection, &int_result));
  EXPECT_EQ(static_cast<uint64_t>(envoy::config::core::v3::INBOUND), int_result);
  envoy_dynamic_module_type_envoy_buffer string_result{};
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_XdsFilterChainName, &string_result));
  EXPECT_EQ("network_filter_chain", absl::string_view(string_result.ptr, string_result.length));
  connection_.stream_info_.downstream_connection_info_provider_->setFilterChainInfo(nullptr);
  EXPECT_TRUE(envoy_dynamic_module_callback_network_filter_get_attribute_string(
      filterPtr(), envoy_dynamic_module_type_attribute_id_XdsFilterChainName, &string_result));
  EXPECT_EQ(0, string_result.length);
}

// =============================================================================
// Tests for the drain started event and should_drain_close.
// =============================================================================

namespace {

// The hooks the module saw, in order, and what should_drain_close answered inside them.
std::vector<std::string> g_drain_hooks;
std::vector<bool> g_should_drain_close_in_hook;

envoy_dynamic_module_type_on_network_filter_data_status
testOnNewConnectionRecorded(envoy_dynamic_module_type_network_filter_envoy_ptr,
                            envoy_dynamic_module_type_network_filter_module_ptr) {
  g_drain_hooks.push_back("new_connection");
  return envoy_dynamic_module_type_on_network_filter_data_status_Continue;
}

void testOnDrainStarted(envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
                        envoy_dynamic_module_type_network_filter_module_ptr) {
  g_drain_hooks.push_back("drain_started");
  g_should_drain_close_in_hook.push_back(
      envoy_dynamic_module_callback_network_filter_should_drain_close(filter_envoy_ptr));
}

// The destroy hook gets no filter pointer, so a module that kept it from an earlier hook uses it.
envoy_dynamic_module_type_network_filter_envoy_ptr g_kept_filter_envoy_ptr = nullptr;
uint64_t g_proactive_drain_delay_in_destroy = 0;

void testOnDestroyAsksShouldDrainClose(envoy_dynamic_module_type_network_filter_module_ptr) {
  g_drain_hooks.push_back("destroy");
  g_should_drain_close_in_hook.push_back(
      envoy_dynamic_module_callback_network_filter_should_drain_close(g_kept_filter_envoy_ptr));
  g_proactive_drain_delay_in_destroy =
      envoy_dynamic_module_callback_network_filter_get_proactive_drain_delay_ms(
          g_kept_filter_envoy_ptr, 0);
}

envoy_dynamic_module_type_network_filter_module_ptr
testOnFilterNewFails(envoy_dynamic_module_type_network_filter_config_module_ptr,
                     envoy_dynamic_module_type_network_filter_envoy_ptr) {
  return nullptr;
}

} // namespace

class DynamicModuleNetworkFilterDrainTest : public Event::TestUsingSimulatedTime,
                                            public testing::Test {
public:
  void SetUp() override {
    g_drain_hooks.clear();
    g_should_drain_close_in_hook.clear();
    g_kept_filter_envoy_ptr = nullptr;
    auto dynamic_module = newDynamicModule(testSharedObjectPath("network_no_op", "c"), false);
    ASSERT_OK(dynamic_module);
    auto filter_config_or_status = newDynamicModuleNetworkFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    ASSERT_OK(filter_config_or_status);
    filter_config_ = filter_config_or_status.value();
    filter_config_->on_network_filter_new_connection_ = testOnNewConnectionRecorded;
    filter_config_->on_network_filter_drain_started_ = testOnDrainStarted;
    filter_config_->server_context_ = server_context_;
    filter_config_->drain_decision_ = drain_decision_;
    filter_config_->drain_close_scope_ = Network::DrainDirection::InboundOnly;

    ON_CALL(server_context_.options_, drainTime())
        .WillByDefault(testing::Return(std::chrono::seconds(100)));
    ON_CALL(read_callbacks_, connection()).WillByDefault(testing::ReturnRef(connection_));
    ON_CALL(connection_, dispatcher()).WillByDefault(testing::ReturnRef(worker_thread_dispatcher_));
  }

  // Creates the filter and registers it with the connection, as a filter chain does. The runtime
  // feature is read here, so a test overrides it first.
  void createFilter() {
    filter_ = std::make_shared<DynamicModuleNetworkFilter>(filter_config_);
    filter_->initializeReadFilterCallbacks(read_callbacks_);
  }

  void* filterPtr() { return static_cast<void*>(filter_.get()); }

  bool shouldDrainClose() {
    return envoy_dynamic_module_callback_network_filter_should_drain_close(filterPtr());
  }

  uint64_t proactiveDrainDelayMs(uint64_t grace_period_ms) {
    return envoy_dynamic_module_callback_network_filter_get_proactive_drain_delay_ms(
        filterPtr(), grace_period_ms);
  }

  Network::ConnectionDrainEvent drainEvent(Server::DrainStrategy strategy) {
    return {simTime().monotonicTime(), strategy};
  }

  // Captures the next post to the worker's dispatcher instead of running it.
  void expectPost(Event::PostCb& captured) {
    EXPECT_CALL(worker_thread_dispatcher_, post(_)).WillOnce([&captured](Event::PostCb cb) {
      captured = std::move(cb);
    });
  }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<Network::MockDrainDecision> drain_decision_;
  DynamicModuleNetworkFilterConfigSharedPtr filter_config_;
  NiceMock<Network::MockReadFilterCallbacks> read_callbacks_;
  NiceMock<Network::MockConnection> connection_;
  NiceMock<Event::MockDispatcher> worker_thread_dispatcher_{"worker_0"};
  std::shared_ptr<DynamicModuleNetworkFilter> filter_;
};

// The drain reaches the module from a posted callback, not inside the notification, and only once
// however often the connection is notified.
TEST_F(DynamicModuleNetworkFilterDrainTest, DrainStartedIsPostedOnce) {
  createFilter();
  filter_->onNewConnection();

  Event::PostCb posted;
  expectPost(posted);
  connection_.raiseConnectionDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_EQ(std::vector<std::string>{"new_connection"}, g_drain_hooks);
  ASSERT_TRUE(posted);

  // A later drain neither posts again nor replaces the first one.
  filter_->onDrain(drainEvent(Server::DrainStrategy::Gradual));
  testing::Mock::VerifyAndClearExpectations(&worker_thread_dispatcher_);

  posted();
  EXPECT_EQ((std::vector<std::string>{"new_connection", "drain_started"}), g_drain_hooks);
  // The hook sees the immediate drain it was posted for.
  EXPECT_EQ(std::vector<bool>{true}, g_should_drain_close_in_hook);
}

// The first drain decides. A gradual drain recorded first stays gradual when an immediate one
// follows, so the decision at the start of its window is false.
TEST_F(DynamicModuleNetworkFilterDrainTest, FirstDrainWins) {
  createFilter();
  ON_CALL(server_context_.api_.random_, random()).WillByDefault(testing::Return(0));
  filter_->onDrain(drainEvent(Server::DrainStrategy::Gradual));
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_FALSE(shouldDrainClose());
}

// The connection replays an earlier drain inline when the filter registers, before the module has
// seen the connection. The event waits for onNewConnection and runs after the module's new
// connection hook.
TEST_F(DynamicModuleNetworkFilterDrainTest, DrainDuringRegistrationWaitsForNewConnection) {
  const Network::ConnectionDrainEvent event = drainEvent(Server::DrainStrategy::Immediate);
  ON_CALL(connection_, addConnectionCallbacks(_))
      .WillByDefault([this, event](Network::ConnectionCallbacks& callbacks) {
        connection_.callbacks_.push_back(&callbacks);
        callbacks.onDrain(event);
      });
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  createFilter();
  testing::Mock::VerifyAndClearExpectations(&worker_thread_dispatcher_);
  EXPECT_TRUE(g_drain_hooks.empty());

  Event::PostCb posted;
  expectPost(posted);
  filter_->onNewConnection();
  ASSERT_TRUE(posted);
  EXPECT_EQ(std::vector<std::string>{"new_connection"}, g_drain_hooks);
  posted();
  EXPECT_EQ((std::vector<std::string>{"new_connection", "drain_started"}), g_drain_hooks);
}

// A filter destroyed before the posted event runs is not called.
TEST_F(DynamicModuleNetworkFilterDrainTest, NoDrainStartedAfterTheFilterIsGone) {
  createFilter();
  filter_->onNewConnection();
  Event::PostCb posted;
  expectPost(posted);
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  filter_.reset();
  posted();
  EXPECT_EQ(std::vector<std::string>{"new_connection"}, g_drain_hooks);
}

// A connection that is closing or closed by the time the event runs does not raise it.
TEST_F(DynamicModuleNetworkFilterDrainTest, NoDrainStartedOnAClosingConnection) {
  for (const auto state :
       {Network::Connection::State::Closing, Network::Connection::State::Closed}) {
    g_drain_hooks.clear();
    connection_.state_ = Network::Connection::State::Open;
    createFilter();
    filter_->onNewConnection();
    Event::PostCb posted;
    expectPost(posted);
    filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
    connection_.state_ = state;
    posted();
    EXPECT_EQ(std::vector<std::string>{"new_connection"}, g_drain_hooks);
    testing::Mock::VerifyAndClearExpectations(&worker_thread_dispatcher_);
  }
}

// A module that exports no hook gets nothing scheduled, whether the drain comes before or after
// the new connection, and still gets the drain decision.
TEST_F(DynamicModuleNetworkFilterDrainTest, NoPostWithoutTheHook) {
  filter_config_->on_network_filter_drain_started_ = nullptr;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  filter_->onNewConnection();
  EXPECT_TRUE(shouldDrainClose());

  createFilter();
  filter_->onNewConnection();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_TRUE(shouldDrainClose());
}

// A filter whose module returned no in-module filter closes its connection on new connection and
// never schedules the event.
TEST_F(DynamicModuleNetworkFilterDrainTest, NoPostWithoutAnInModuleFilter) {
  filter_config_->on_network_filter_new_ = testOnFilterNewFails;
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onNewConnection());
  EXPECT_TRUE(g_drain_hooks.empty());
}

TEST_F(DynamicModuleNetworkFilterDrainTest, ShouldDrainCloseWithoutADrain) {
  createFilter();
  EXPECT_CALL(drain_decision_, drainClose(_)).Times(0);
  EXPECT_FALSE(shouldDrainClose());
}

// An immediate drain closes at once, without a random number.
TEST_F(DynamicModuleNetworkFilterDrainTest, ShouldDrainCloseImmediately) {
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_CALL(server_context_.api_.random_, random()).Times(0);
  EXPECT_TRUE(shouldDrainClose());
}

// A gradual drain ramps over the first half of the drain time, as the HTTP connection manager's
// does. It never closes at the start and always closes from 50 of the 100 seconds on. Within the
// ramp each call draws a random number, which decides it modulo the 50 second ramp against the
// elapsed whole seconds.
TEST_F(DynamicModuleNetworkFilterDrainTest, ShouldDrainCloseRampsOverHalfAGradualDrain) {
  createFilter();
  const MonotonicTime start = simTime().monotonicTime();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Gradual));
  EXPECT_CALL(server_context_.api_.random_, random()).WillOnce(testing::Return(0));
  EXPECT_FALSE(shouldDrainClose());

  // Draws of 74 and 75 are 24 and 25 within the ramp. Over the whole drain time they would both
  // keep the connection open.
  simTime().setMonotonicTime(start + std::chrono::seconds(25));
  EXPECT_CALL(server_context_.api_.random_, random())
      .WillOnce(testing::Return(74))
      .WillOnce(testing::Return(75));
  EXPECT_TRUE(shouldDrainClose());
  EXPECT_FALSE(shouldDrainClose());

  // 25.9 seconds count as 25, so a draw of 75 still keeps the connection open.
  simTime().setMonotonicTime(start + std::chrono::milliseconds(25900));
  EXPECT_CALL(server_context_.api_.random_, random()).WillOnce(testing::Return(75));
  EXPECT_FALSE(shouldDrainClose());

  simTime().setMonotonicTime(start + std::chrono::seconds(50));
  EXPECT_CALL(server_context_.api_.random_, random()).Times(0);
  EXPECT_TRUE(shouldDrainClose());
}

// With a 100 second drain time and a 1 second grace period, the delay ends in the window from
// 66.666 to 99 seconds after the drain started. A draw of 0 gives its start and a draw of one less
// than its 32334 ms span gives its end, both less the time elapsed since the drain started.
TEST_F(DynamicModuleNetworkFilterDrainTest, ProactiveDrainDelaySpansTheEndOfTheWindow) {
  createFilter();
  const MonotonicTime start = simTime().monotonicTime();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Gradual));
  EXPECT_CALL(server_context_.api_.random_, random())
      .WillOnce(testing::Return(0))
      .WillOnce(testing::Return(32333))
      .WillOnce(testing::Return(32334));
  EXPECT_EQ(66666, proactiveDrainDelayMs(1000));
  EXPECT_EQ(98999, proactiveDrainDelayMs(1000));
  EXPECT_EQ(66666, proactiveDrainDelayMs(1000));

  simTime().setMonotonicTime(start + std::chrono::seconds(10));
  EXPECT_CALL(server_context_.api_.random_, random()).WillOnce(testing::Return(0));
  EXPECT_EQ(56666, proactiveDrainDelayMs(1000));
}

// The delay is the same under the immediate strategy, since an idle connection reads nothing that
// would let should_drain_close close it.
TEST_F(DynamicModuleNetworkFilterDrainTest, ProactiveDrainDelayUnderAnImmediateDrain) {
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_CALL(server_context_.api_.random_, random()).WillOnce(testing::Return(0));
  EXPECT_EQ(66666, proactiveDrainDelayMs(1000));
}

// No delay without a drain, once the window has opened, or when the grace period leaves no window.
TEST_F(DynamicModuleNetworkFilterDrainTest, NoProactiveDrainDelay) {
  createFilter();
  EXPECT_CALL(server_context_.api_.random_, random()).Times(0);
  EXPECT_EQ(0, proactiveDrainDelayMs(1000));

  const MonotonicTime start = simTime().monotonicTime();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Gradual));
  // The window starts at 66.666 seconds, so a grace period of 33.334 seconds or more closes it.
  EXPECT_EQ(0, proactiveDrainDelayMs(33334));
  EXPECT_EQ(0, proactiveDrainDelayMs(std::numeric_limits<uint64_t>::max()));

  simTime().setMonotonicTime(start + std::chrono::milliseconds(66666));
  EXPECT_EQ(0, proactiveDrainDelayMs(1000));
}

// A filter whose read callbacks are gone, and a filter in its destroy hook, give no delay.
TEST_F(DynamicModuleNetworkFilterDrainTest, NoProactiveDrainDelayOutsideTheConnection) {
  // A drain recorded before the callbacks go away would otherwise give a delay.
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Gradual));
  filter_->setCallbacksForTest(nullptr);
  EXPECT_EQ(0, proactiveDrainDelayMs(0));
  filter_.reset();

  filter_config_->on_network_filter_destroy_ = testOnDestroyAsksShouldDrainClose;
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Gradual));
  EXPECT_EQ(66666, proactiveDrainDelayMs(0));
  g_kept_filter_envoy_ptr = filterPtr();
  g_proactive_drain_delay_in_destroy = 1;
  filter_.reset();
  EXPECT_EQ(0, g_proactive_drain_delay_in_destroy);
}

// A failing health check drains the connection of a DEFAULT listener without a drain notification,
// and not that of a MODIFY_ONLY listener, whose drain type the filter reads from the connection.
TEST_F(DynamicModuleNetworkFilterDrainTest, ShouldDrainCloseOnAFailedHealthCheck) {
  ON_CALL(server_context_, healthCheckFailed()).WillByDefault(testing::Return(true));
  createFilter();
  EXPECT_TRUE(shouldDrainClose());

  auto listener_info = std::make_shared<NiceMock<Network::MockListenerInfo>>();
  ON_CALL(*listener_info, drainType())
      .WillByDefault(testing::Return(envoy::config::listener::v3::Listener::MODIFY_ONLY));
  connection_.stream_info_.downstream_connection_info_provider_->setListenerInfo(listener_info);
  createFilter();
  EXPECT_FALSE(shouldDrainClose());
}

// With the runtime feature off, the drain is dropped, as the HTTP connection manager drops it. No
// event is posted and no proactive delay is given, and the decision comes from the drain decision
// of the filter chain in the configured scope.
TEST_F(DynamicModuleNetworkFilterDrainTest, ShouldDrainCloseWithTheRuntimeFeatureOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  createFilter();
  filter_->onNewConnection();
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_EQ(0, proactiveDrainDelayMs(1000));
  EXPECT_CALL(drain_decision_, drainClose(Network::DrainDirection::InboundOnly))
      .WillOnce(testing::Return(false))
      .WillOnce(testing::Return(true));
  EXPECT_FALSE(shouldDrainClose());
  EXPECT_TRUE(shouldDrainClose());
}

// The filter reads the runtime feature when it is created. One created with it on keeps posting the
// event and deciding from it after the feature is turned off.
TEST_F(DynamicModuleNetworkFilterDrainTest, RuntimeFeatureOnIsLatched) {
  createFilter();
  filter_->onNewConnection();
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  Event::PostCb posted;
  expectPost(posted);
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  ASSERT_TRUE(posted);
  posted();
  EXPECT_EQ((std::vector<std::string>{"new_connection", "drain_started"}), g_drain_hooks);
  EXPECT_CALL(drain_decision_, drainClose(_)).Times(0);
  EXPECT_TRUE(shouldDrainClose());
}

// One created with the feature off keeps dropping the drain and asking the drain decision after
// the feature is turned on.
TEST_F(DynamicModuleNetworkFilterDrainTest, RuntimeFeatureOffIsLatched) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  createFilter();
  filter_->onNewConnection();
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "true"}});
  EXPECT_CALL(worker_thread_dispatcher_, post(_)).Times(0);
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_CALL(drain_decision_, drainClose(Network::DrainDirection::InboundOnly))
      .WillOnce(testing::Return(false));
  EXPECT_FALSE(shouldDrainClose());
}

// A filter whose read callbacks are gone, and a filter in its destroy hook, answer false.
TEST_F(DynamicModuleNetworkFilterDrainTest, ShouldDrainCloseOutsideTheConnection) {
  // A drain recorded before the callbacks go away would otherwise close the connection.
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  filter_->setCallbacksForTest(nullptr);
  EXPECT_FALSE(shouldDrainClose());
  filter_.reset();

  filter_config_->on_network_filter_destroy_ = testOnDestroyAsksShouldDrainClose;
  createFilter();
  filter_->onDrain(drainEvent(Server::DrainStrategy::Immediate));
  EXPECT_TRUE(shouldDrainClose());
  g_kept_filter_envoy_ptr = filterPtr();
  filter_.reset();
  EXPECT_EQ(std::vector<std::string>{"destroy"}, g_drain_hooks);
  EXPECT_EQ(std::vector<bool>{false}, g_should_drain_close_in_hook);
}

} // namespace NetworkFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
