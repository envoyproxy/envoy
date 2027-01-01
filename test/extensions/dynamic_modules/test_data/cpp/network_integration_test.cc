#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <stdexcept>

#include "source/extensions/dynamic_modules/sdk/cpp/sdk_network.h"

#include "test/extensions/dynamic_modules/test_data/cpp/pending_task.h"

namespace Envoy {
namespace DynamicModules {

class FlowControlFilter : public NetworkFilter {
public:
  explicit FlowControlFilter(NetworkFilterHandle& handle) : handle_(handle) {}

  NetworkFilterStatus onNewConnection() override { return NetworkFilterStatus::Continue; }

  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    if (!reads_disabled_) {
      const auto disable_status = handle_.readDisable(true);
      assert(disable_status == NetworkReadDisableStatus::TransitionedToReadDisabled);
      assert(!handle_.readEnabled());
      reads_disabled_ = true;

      const auto enable_status = handle_.readDisable(false);
      assert(enable_status == NetworkReadDisableStatus::TransitionedToReadEnabled);
      assert(handle_.readEnabled());
    }
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }

  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override {}

private:
  NetworkFilterHandle& handle_;
  bool reads_disabled_{false};
};

class FlowControlFactory : public NetworkFilterFactory {
public:
  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle& handle) override {
    return std::make_unique<FlowControlFilter>(handle);
  }
};

class FlowControlConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle&,
                                               std::string_view) override {
    return std::make_unique<FlowControlFactory>();
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(FlowControlConfigFactory, "flow_control");

class ConnectionStateFilter : public NetworkFilter {
public:
  explicit ConnectionStateFilter(NetworkFilterHandle& handle) : handle_(handle) {}

  NetworkFilterStatus onNewConnection() override {
    assert(handle_.getConnectionState() == NetworkConnectionState::Open);
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    assert(handle_.getConnectionState() == NetworkConnectionState::Open);
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    assert(handle_.getConnectionState() == NetworkConnectionState::Open);
    return NetworkFilterStatus::Continue;
  }

  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override {}

private:
  NetworkFilterHandle& handle_;
};

class ConnectionStateFactory : public NetworkFilterFactory {
public:
  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle& handle) override {
    return std::make_unique<ConnectionStateFilter>(handle);
  }
};

class ConnectionStateConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle&,
                                               std::string_view) override {
    return std::make_unique<ConnectionStateFactory>();
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(ConnectionStateConfigFactory, "connection_state");

class HalfCloseFilter : public NetworkFilter {
public:
  explicit HalfCloseFilter(NetworkFilterHandle& handle) : handle_(handle) {}

  NetworkFilterStatus onNewConnection() override {
    assert(handle_.isHalfCloseEnabled());
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    handle_.enableHalfClose(false);
    assert(!handle_.isHalfCloseEnabled());
    handle_.enableHalfClose(true);
    assert(handle_.isHalfCloseEnabled());
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }

  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override {}

private:
  NetworkFilterHandle& handle_;
};

class HalfCloseFactory : public NetworkFilterFactory {
public:
  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle& handle) override {
    return std::make_unique<HalfCloseFilter>(handle);
  }
};

class HalfCloseConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle&,
                                               std::string_view) override {
    return std::make_unique<HalfCloseFactory>();
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(HalfCloseConfigFactory, "half_close");

class BufferLimitsFilter : public NetworkFilter {
public:
  explicit BufferLimitsFilter(NetworkFilterHandle& handle) : handle_(handle) {}

  NetworkFilterStatus onNewConnection() override {
    initial_buffer_limit_ = handle_.getBufferLimit();
    handle_.setBufferLimits(32768);
    assert(handle_.getBufferLimit() == 32768);
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }

  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override {}

  void onAboveWriteBufferHighWatermark() override { above_high_watermark_called_ = true; }
  void onBelowWriteBufferLowWatermark() override { below_low_watermark_called_ = true; }

private:
  NetworkFilterHandle& handle_;
  inline static bool above_high_watermark_called_{false};
  inline static bool below_low_watermark_called_{false};
  inline static uint32_t initial_buffer_limit_{0};
};

class BufferLimitsFactory : public NetworkFilterFactory {
public:
  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle& handle) override {
    return std::make_unique<BufferLimitsFilter>(handle);
  }
};

class BufferLimitsConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle&,
                                               std::string_view) override {
    return std::make_unique<BufferLimitsFactory>();
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(BufferLimitsConfigFactory, "buffer_limits");

class DynamicMetadataFilter : public NetworkFilter {
public:
  explicit DynamicMetadataFilter(NetworkFilterHandle& handle) : handle_(handle) {}

  NetworkFilterStatus onNewConnection() override {
    // A serialized google.protobuf.Struct with "k" set to "v".
    static constexpr char serialized_struct[] = {0x0a, 0x08, 0x0a, 0x01, 0x6b,
                                                 0x12, 0x03, 0x1a, 0x01, 0x76};
    // Stop the chain instead of asserting, since assert is compiled out in opt builds.
    if (!handle_.setMetadataStruct(
            "dynamic_modules.struct",
            std::string_view(serialized_struct, sizeof(serialized_struct))) ||
        handle_.getMetadataString("dynamic_modules.struct", "k") != "v") {
      return NetworkFilterStatus::Stop;
    }

    // A serialized google.protobuf.Any with type URL "t/x" and value 0x01 0x02.
    static constexpr char serialized_any[] = {0x0a, 0x03, 0x74, 0x2f, 0x78, 0x12, 0x02, 0x01, 0x02};
    if (!handle_.setTypedMetadata("dynamic_modules.typed",
                                  std::string_view(serialized_any, sizeof(serialized_any)))) {
      return NetworkFilterStatus::Stop;
    }

    // A struct that does not parse and an Any without a type URL are rejected.
    if (handle_.setMetadataStruct("dynamic_modules.struct", std::string_view("\x0f", 1)) ||
        handle_.setTypedMetadata("dynamic_modules.typed", {})) {
      return NetworkFilterStatus::Stop;
    }
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }

  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }

  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override {}

private:
  NetworkFilterHandle& handle_;
};

class DynamicMetadataFactory : public NetworkFilterFactory {
public:
  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle& handle) override {
    return std::make_unique<DynamicMetadataFilter>(handle);
  }
};

class DynamicMetadataConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle&,
                                               std::string_view) override {
    return std::make_unique<DynamicMetadataFactory>();
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(DynamicMetadataConfigFactory, "dynamic_metadata");

// Closes a new connection when the load shed point named in the filter config sheds it.
class LoadShedPointFilter : public NetworkFilter {
public:
  LoadShedPointFilter(NetworkFilterHandle& handle, bool shed_load)
      : handle_(handle), shed_load_(shed_load) {}

  NetworkFilterStatus onNewConnection() override {
    if (!shed_load_) {
      return NetworkFilterStatus::Continue;
    }
    handle_.close(NetworkConnectionCloseType::NoFlush);
    return NetworkFilterStatus::Stop;
  }
  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override {}

private:
  NetworkFilterHandle& handle_;
  const bool shed_load_;
};

class LoadShedPointFactory : public NetworkFilterFactory {
public:
  explicit LoadShedPointFactory(std::unique_ptr<LoadShedPoint> load_shed_point)
      : load_shed_point_(std::move(load_shed_point)) {}

  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle& handle) override {
    return std::make_unique<LoadShedPointFilter>(handle, load_shed_point_ != nullptr &&
                                                             load_shed_point_->shouldShedLoad());
  }

private:
  const std::unique_ptr<LoadShedPoint> load_shed_point_;
};

class LoadShedPointConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle& handle,
                                               std::string_view config) override {
    return std::make_unique<LoadShedPointFactory>(handle.getLoadShedPoint(config));
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(LoadShedPointConfigFactory, "load_shed_point");

// The filters and factories of throw_on_destroy that the SDK freed although their onDestroy threw.
std::atomic<uint64_t> freed_throw_on_destroy_filters{0};
std::atomic<uint64_t> freed_throw_on_destroy_factories{0};

extern "C" uint64_t throw_on_destroy_freed_filters() {
  return freed_throw_on_destroy_filters.load();
}

extern "C" uint64_t throw_on_destroy_freed_factories() {
  return freed_throw_on_destroy_factories.load();
}

// A filter and a factory whose onDestroy throws, such as on a refused allocation, so that the
// destroy hooks of the SDK can be checked to free them anyway.
class ThrowOnDestroyFilter : public NetworkFilter {
public:
  ~ThrowOnDestroyFilter() override { freed_throw_on_destroy_filters.fetch_add(1); }

  NetworkFilterStatus onNewConnection() override { return NetworkFilterStatus::Continue; }
  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override { throw std::runtime_error("onDestroy failed on purpose"); }
};

class ThrowOnDestroyFactory : public NetworkFilterFactory {
public:
  ~ThrowOnDestroyFactory() override { freed_throw_on_destroy_factories.fetch_add(1); }

  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle&) override {
    return std::make_unique<ThrowOnDestroyFilter>();
  }
  void onDestroy() override { throw std::runtime_error("onDestroy failed on purpose"); }
};

class ThrowOnDestroyConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle&,
                                               std::string_view) override {
    return std::make_unique<ThrowOnDestroyFactory>();
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(ThrowOnDestroyConfigFactory, "throw_on_destroy");

// Enables the write buffer drained event on new connection and counts each event that finds the
// connection's write buffer empty.
class WriteBufferDrainedFilter : public NetworkFilter {
public:
  WriteBufferDrainedFilter(NetworkFilterHandle& handle, MetricID drained_total)
      : handle_(handle), drained_total_(drained_total) {}

  NetworkFilterStatus onNewConnection() override {
    const bool enabled = handle_.enableWriteBufferDrainedEvents();
    assert(enabled);
    static_cast<void>(enabled);
    return NetworkFilterStatus::Continue;
  }
  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override {}

  void onWriteBufferDrained() override {
    if (handle_.getConnectionWriteBufferLength() == std::optional<uint64_t>(0)) {
      handle_.incrementCounterValue(drained_total_, 1);
    }
  }

private:
  NetworkFilterHandle& handle_;
  const MetricID drained_total_;
};

class WriteBufferDrainedFactory : public NetworkFilterFactory {
public:
  explicit WriteBufferDrainedFactory(MetricID drained_total) : drained_total_(drained_total) {}

  std::unique_ptr<NetworkFilter> create(NetworkFilterHandle& handle) override {
    return std::make_unique<WriteBufferDrainedFilter>(handle, drained_total_);
  }

private:
  const MetricID drained_total_;
};

class WriteBufferDrainedConfigFactory : public NetworkFilterConfigFactory {
public:
  std::unique_ptr<NetworkFilterFactory> create(NetworkFilterConfigHandle& handle,
                                               std::string_view) override {
    return std::make_unique<WriteBufferDrainedFactory>(
        handle.defineCounter("write_buffer_drained_total").first);
  }
};

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(WriteBufferDrainedConfigFactory, "write_buffer_drained");

class PendingTaskFilter : public NetworkFilter {
public:
  PendingTaskFilter(NetworkFilterHandle& handle, const std::string& mode) : tasks_(handle, mode) {}

  NetworkFilterStatus onNewConnection() override {
    tasks_.start();
    return NetworkFilterStatus::Stop;
  }
  NetworkFilterStatus onRead(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  NetworkFilterStatus onWrite(NetworkBuffer&, bool) override {
    return NetworkFilterStatus::Continue;
  }
  void onEvent(NetworkConnectionEvent) override {}
  void onDestroy() override { tasks_.destroy(); }

private:
  PendingTaskOwner tasks_;
};

class PendingTaskNetworkFactory
    : public PendingTaskFactory<PendingTaskFilter, NetworkFilter, NetworkFilterHandle,
                                NetworkFilterFactory, NetworkFilterConfigHandle> {
public:
  using PendingTaskFactory::PendingTaskFactory;
  void onDestroy() override { tasks_.destroyFactory(); }
};
using PendingTaskNetworkConfigFactory =
    PendingTaskConfigFactory<PendingTaskNetworkFactory, NetworkFilterFactory,
                             NetworkFilterConfigHandle, NetworkFilterConfigFactory>;

REGISTER_NETWORK_FILTER_CONFIG_FACTORY(PendingTaskNetworkConfigFactory, "pending_task");

} // namespace DynamicModules
} // namespace Envoy
