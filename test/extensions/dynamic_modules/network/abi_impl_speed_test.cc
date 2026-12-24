// Times how a network filter forwards bytes of read slices it took to the next read filter, by
// copying them with inject_read_data, or by handing the slices back with inject_read_buffer_slice.
// Each iteration reads slabs as a socket read does and fills them with a pattern, and the next
// filter moves the injected bytes into a buffer and drains it, as tcp_proxy and a socket write do.
// The next filter is a mock, so a chain run here costs less than a real one, which a hand-back pays
// once per slice. Run it with --compilation_mode=opt on a quiet host.

#include <cstring>
#include <memory>
#include <string>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/filters/network/dynamic_modules/filter.h"
#include "source/extensions/filters/network/dynamic_modules/filter_config.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/environment.h"

#include "benchmark/benchmark.h"
#include "tools/cpp/runfiles/runfiles.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace NetworkFilters {
namespace {

// The size of each slab a socket read fills, and the most slabs one read fills.
constexpr uint64_t ReadSlabSize = 16384;
constexpr uint64_t ReadSlabsPerRead = 8;

class InjectBench {
public:
  InjectBench() {
    // The benchmark main sets up no runfiles, so the test module is found through TEST_SRCDIR,
    // which bazel test sets and a direct run of the binary sets to its runfiles directory. The
    // runfiles live for the whole process, since TestEnvironment keeps a pointer to them.
    static bazel::tools::cpp::runfiles::Runfiles* const runfiles = [] {
      std::string error;
      auto* created =
          bazel::tools::cpp::runfiles::Runfiles::CreateForTest(BAZEL_CURRENT_REPOSITORY, &error);
      RELEASE_ASSERT(created != nullptr, error);
      return created;
    }();
    TestEnvironment::setRunfiles(runfiles);

    auto dynamic_module = newDynamicModule(testSharedObjectPath("network_no_op", "c"), false);
    RELEASE_ASSERT(dynamic_module.ok(), std::string(dynamic_module.status().message()));
    auto config = newDynamicModuleNetworkFilterConfig(
        "speed_test", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), dispatcher_);
    RELEASE_ASSERT(config.ok(), std::string(config.status().message()));
    filter_ = std::make_shared<DynamicModuleNetworkFilter>(config.value());

    ON_CALL(read_callbacks_, connection()).WillByDefault(testing::ReturnRef(connection_));
    ON_CALL(connection_, dispatcher()).WillByDefault(testing::ReturnRef(dispatcher_));
    ON_CALL(read_callbacks_, injectReadDataToFilterChain(testing::_, testing::_))
        .WillByDefault([this](Buffer::Instance& data, bool) {
          forwarded_ += data.length();
          next_filter_buffer_.move(data);
          next_filter_buffer_.drain(next_filter_buffer_.length());
        });
    filter_->initializeReadFilterCallbacks(read_callbacks_);
    RELEASE_ASSERT(filter_->onNewConnection() == Network::FilterStatus::Continue,
                   "the module refused the connection");
    filter_->setCurrentReadBufferForTest(&read_buffer_);
  }

  ~InjectBench() {
    filter_->setCurrentReadBufferForTest(nullptr);
    filter_->onEvent(Network::ConnectionEvent::LocalClose);
  }

  void* filterPtr() { return filter_.get(); }

  // Reads `slabs` slabs into the read buffer in one read, with a pattern so a copy reads real
  // bytes.
  void readSlabs(uint64_t slabs) {
    Buffer::Reservation reservation = read_buffer_.reserveForRead();
    RELEASE_ASSERT(reservation.numSlices() >= slabs, "the read reserved too few slabs");
    for (uint64_t i = 0; i < slabs; ++i) {
      RELEASE_ASSERT(reservation.slices()[i].len_ == ReadSlabSize, "a slab is not 16 KiB");
      memset(reservation.slices()[i].mem_, 'a' + i, ReadSlabSize);
    }
    reservation.commit(slabs * ReadSlabSize);
  }

  // Takes the front slab, as a module that forwards each read does.
  envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr
  takeSlab(envoy_dynamic_module_type_network_filter_buffer_slice_data& data) {
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice = nullptr;
    const bool taken = envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice(
        filterPtr(), &slice, &data);
    RELEASE_ASSERT(taken && data.length == ReadSlabSize, "the read slab was not taken whole");
    return slice;
  }

  uint64_t forwarded() const { return forwarded_; }

private:
  Stats::IsolatedStoreImpl stats_;
  testing::NiceMock<Upstream::MockClusterManager> cluster_manager_;
  testing::NiceMock<Event::MockDispatcher> dispatcher_;
  testing::NiceMock<Network::MockReadFilterCallbacks> read_callbacks_;
  testing::NiceMock<Network::MockConnection> connection_;
  Buffer::OwnedImpl read_buffer_;
  Buffer::OwnedImpl next_filter_buffer_;
  uint64_t forwarded_ = 0;
  std::shared_ptr<DynamicModuleNetworkFilter> filter_;
};

// Forwards the first state.range(0) bytes of a one-slab read by copying them.
void bmInjectReadDataCopy(benchmark::State& state) {
  InjectBench bench;
  const size_t length = state.range(0);
  for (auto _ : state) { // NOLINT
    bench.readSlabs(1);
    envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
    auto* slice = bench.takeSlab(data);
    envoy_dynamic_module_callback_network_filter_inject_read_data(bench.filterPtr(),
                                                                  {data.ptr, length}, false);
    envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  }
  RELEASE_ASSERT(bench.forwarded() == state.iterations() * length, "bytes went missing");
  state.SetBytesProcessed(state.iterations() * length);
}
BENCHMARK(bmInjectReadDataCopy)->Arg(1024)->Arg(4096)->Arg(ReadSlabSize);

// Forwards the first state.range(0) bytes of a one-slab read by handing the slab back. At 1 KiB the
// hand-back takes its copy fallback, so that case measures the copy through the hand-back callback.
void bmInjectReadBufferSliceHandBack(benchmark::State& state) {
  InjectBench bench;
  const size_t length = state.range(0);
  for (auto _ : state) { // NOLINT
    bench.readSlabs(1);
    envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
    auto* slice = bench.takeSlab(data);
    const bool handed_back = envoy_dynamic_module_callback_network_filter_inject_read_buffer_slice(
        bench.filterPtr(), slice, 0, length, false);
    RELEASE_ASSERT(handed_back, "the slab was not handed back");
  }
  RELEASE_ASSERT(bench.forwarded() == state.iterations() * length, "bytes went missing");
  state.SetBytesProcessed(state.iterations() * length);
}
BENCHMARK(bmInjectReadBufferSliceHandBack)->Arg(1024)->Arg(4096)->Arg(ReadSlabSize);

// Forwards a read of eight slabs with one copying inject of all 128 KiB from the module's own
// buffer, after draining the read. The module would first have copied the bytes into that buffer,
// which this leaves out, so it is the cheapest a copy can be.
void bmEightSlabReadInjectReadDataCopy(benchmark::State& state) {
  InjectBench bench;
  const uint64_t length = ReadSlabsPerRead * ReadSlabSize;
  const std::string module_bytes(length, 'm');
  for (auto _ : state) { // NOLINT
    bench.readSlabs(ReadSlabsPerRead);
    envoy_dynamic_module_callback_network_filter_drain_read_buffer(bench.filterPtr(), length);
    envoy_dynamic_module_callback_network_filter_inject_read_data(
        bench.filterPtr(), {module_bytes.data(), module_bytes.size()}, false);
  }
  RELEASE_ASSERT(bench.forwarded() == state.iterations() * length, "bytes went missing");
  state.SetBytesProcessed(state.iterations() * length);
}
BENCHMARK(bmEightSlabReadInjectReadDataCopy);

// Forwards a read of eight slabs by taking each slab and handing it back, which runs the rest of
// the chain once per slab.
void bmEightSlabReadHandBackEachSlab(benchmark::State& state) {
  InjectBench bench;
  const uint64_t length = ReadSlabsPerRead * ReadSlabSize;
  for (auto _ : state) { // NOLINT
    bench.readSlabs(ReadSlabsPerRead);
    for (uint64_t i = 0; i < ReadSlabsPerRead; ++i) {
      envoy_dynamic_module_type_network_filter_buffer_slice_data data{nullptr, 0};
      auto* slice = bench.takeSlab(data);
      const bool handed_back =
          envoy_dynamic_module_callback_network_filter_inject_read_buffer_slice(
              bench.filterPtr(), slice, 0, data.length, false);
      RELEASE_ASSERT(handed_back, "the slab was not handed back");
    }
  }
  RELEASE_ASSERT(bench.forwarded() == state.iterations() * length, "bytes went missing");
  state.SetBytesProcessed(state.iterations() * length);
}
BENCHMARK(bmEightSlabReadHandBackEachSlab);

} // namespace
} // namespace NetworkFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
