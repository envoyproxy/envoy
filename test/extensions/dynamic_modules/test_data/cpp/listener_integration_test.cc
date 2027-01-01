#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <stdexcept>

#include "source/extensions/dynamic_modules/sdk/cpp/sdk_listener.h"

#include "test/extensions/dynamic_modules/test_data/cpp/pending_task.h"

namespace Envoy {
namespace DynamicModules {

class WriteToSocketFilter : public ListenerFilter {
public:
  explicit WriteToSocketFilter(ListenerFilterHandle& handle) : handle_(handle) {}

  ListenerFilterStatus onAccept() override {
    assert(handle_.getConnectionStartTimeMs() > 0);
    assert(handle_.getRemoteAddress().has_value());
    assert(handle_.getLocalAddress().has_value());
    handle_.setRequestedServerName("sdk.listener.test");
    handle_.setDetectedTransportProtocol("sdk_listener");
    return ListenerFilterStatus::Continue;
  }

private:
  ListenerFilterHandle& handle_;
};

class WriteToSocketFactory : public ListenerFilterFactory {
public:
  std::unique_ptr<ListenerFilter> create(ListenerFilterHandle& handle) override {
    return std::make_unique<WriteToSocketFilter>(handle);
  }
};

class WriteToSocketConfigFactory : public ListenerFilterConfigFactory {
public:
  std::unique_ptr<ListenerFilterFactory> create(ListenerFilterConfigHandle&,
                                                std::string_view) override {
    return std::make_unique<WriteToSocketFactory>();
  }
};

REGISTER_LISTENER_FILTER_CONFIG_FACTORY(WriteToSocketConfigFactory, "write_to_socket");

class BufferReadFilter : public ListenerFilter {
public:
  explicit BufferReadFilter(ListenerFilterHandle& handle) : handle_(handle) {}

  ListenerFilterStatus onAccept() override { return ListenerFilterStatus::StopIteration; }

  ListenerFilterStatus onData(size_t data_length) override {
    assert(data_length >= 4);
    const auto chunk = handle_.getBufferChunk();
    assert(chunk.has_value());
    assert(chunk->toStringView().substr(0, 4) == "ping");
    assert(handle_.currentMaxReadBytes() == 4);
    return ListenerFilterStatus::Continue;
  }

  size_t maxReadBytes() override { return 4; }

private:
  ListenerFilterHandle& handle_;
};

class BufferReadFactory : public ListenerFilterFactory {
public:
  std::unique_ptr<ListenerFilter> create(ListenerFilterHandle& handle) override {
    return std::make_unique<BufferReadFilter>(handle);
  }
};

class BufferReadConfigFactory : public ListenerFilterConfigFactory {
public:
  std::unique_ptr<ListenerFilterFactory> create(ListenerFilterConfigHandle&,
                                                std::string_view) override {
    return std::make_unique<BufferReadFactory>();
  }
};

REGISTER_LISTENER_FILTER_CONFIG_FACTORY(BufferReadConfigFactory, "buffer_read");

class DynamicMetadataFilter : public ListenerFilter {
public:
  explicit DynamicMetadataFilter(ListenerFilterHandle& handle) : handle_(handle) {}

  ListenerFilterStatus onAccept() override {
    // A serialized google.protobuf.Struct with "k" set to "v".
    static constexpr char serialized_struct[] = {0x0a, 0x08, 0x0a, 0x01, 0x6b,
                                                 0x12, 0x03, 0x1a, 0x01, 0x76};
    // Stop the chain instead of asserting, since assert is compiled out in opt builds.
    if (!handle_.setDynamicMetadataStruct(
            "dynamic_modules.struct",
            std::string_view(serialized_struct, sizeof(serialized_struct))) ||
        handle_.getDynamicMetadataString("dynamic_modules.struct", "k") != "v") {
      return ListenerFilterStatus::StopIteration;
    }

    // A serialized google.protobuf.Any with type URL "t/x" and value 0x01 0x02.
    static constexpr char serialized_any[] = {0x0a, 0x03, 0x74, 0x2f, 0x78, 0x12, 0x02, 0x01, 0x02};
    if (!handle_.setDynamicTypedMetadata(
            "dynamic_modules.typed", std::string_view(serialized_any, sizeof(serialized_any)))) {
      return ListenerFilterStatus::StopIteration;
    }

    // A struct that does not parse and an Any without a type URL are rejected.
    if (handle_.setDynamicMetadataStruct("dynamic_modules.struct", std::string_view("\x0f", 1)) ||
        handle_.setDynamicTypedMetadata("dynamic_modules.typed", {})) {
      return ListenerFilterStatus::StopIteration;
    }
    return ListenerFilterStatus::Continue;
  }

private:
  ListenerFilterHandle& handle_;
};

class DynamicMetadataFactory : public ListenerFilterFactory {
public:
  std::unique_ptr<ListenerFilter> create(ListenerFilterHandle& handle) override {
    return std::make_unique<DynamicMetadataFilter>(handle);
  }
};

class DynamicMetadataConfigFactory : public ListenerFilterConfigFactory {
public:
  std::unique_ptr<ListenerFilterFactory> create(ListenerFilterConfigHandle&,
                                                std::string_view) override {
    return std::make_unique<DynamicMetadataFactory>();
  }
};

REGISTER_LISTENER_FILTER_CONFIG_FACTORY(DynamicMetadataConfigFactory, "dynamic_metadata");

// Closes an accepted socket when the load shed point named in the filter config sheds it.
class LoadShedPointFilter : public ListenerFilter {
public:
  LoadShedPointFilter(ListenerFilterHandle& handle, bool shed_load)
      : handle_(handle), shed_load_(shed_load) {}

  ListenerFilterStatus onAccept() override {
    if (!shed_load_) {
      return ListenerFilterStatus::Continue;
    }
    handle_.closeSocket("load_shed");
    return ListenerFilterStatus::StopIteration;
  }

private:
  ListenerFilterHandle& handle_;
  const bool shed_load_;
};

class LoadShedPointFactory : public ListenerFilterFactory {
public:
  explicit LoadShedPointFactory(std::unique_ptr<LoadShedPoint> load_shed_point)
      : load_shed_point_(std::move(load_shed_point)) {}

  std::unique_ptr<ListenerFilter> create(ListenerFilterHandle& handle) override {
    return std::make_unique<LoadShedPointFilter>(handle, load_shed_point_ != nullptr &&
                                                             load_shed_point_->shouldShedLoad());
  }

private:
  const std::unique_ptr<LoadShedPoint> load_shed_point_;
};

class LoadShedPointConfigFactory : public ListenerFilterConfigFactory {
public:
  std::unique_ptr<ListenerFilterFactory> create(ListenerFilterConfigHandle& handle,
                                                std::string_view config) override {
    return std::make_unique<LoadShedPointFactory>(handle.getLoadShedPoint(config));
  }
};

REGISTER_LISTENER_FILTER_CONFIG_FACTORY(LoadShedPointConfigFactory, "load_shed_point");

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
class ThrowOnDestroyFilter : public ListenerFilter {
public:
  ~ThrowOnDestroyFilter() override { freed_throw_on_destroy_filters.fetch_add(1); }

  ListenerFilterStatus onAccept() override { return ListenerFilterStatus::Continue; }
  void onDestroy() override { throw std::runtime_error("onDestroy failed on purpose"); }
};

class ThrowOnDestroyFactory : public ListenerFilterFactory {
public:
  ~ThrowOnDestroyFactory() override { freed_throw_on_destroy_factories.fetch_add(1); }

  std::unique_ptr<ListenerFilter> create(ListenerFilterHandle&) override {
    return std::make_unique<ThrowOnDestroyFilter>();
  }
  void onDestroy() override { throw std::runtime_error("onDestroy failed on purpose"); }
};

class ThrowOnDestroyConfigFactory : public ListenerFilterConfigFactory {
public:
  std::unique_ptr<ListenerFilterFactory> create(ListenerFilterConfigHandle&,
                                                std::string_view) override {
    return std::make_unique<ThrowOnDestroyFactory>();
  }
};

REGISTER_LISTENER_FILTER_CONFIG_FACTORY(ThrowOnDestroyConfigFactory, "throw_on_destroy");

class PendingTaskFilter : public ListenerFilter {
public:
  PendingTaskFilter(ListenerFilterHandle& handle, const std::string& mode) : tasks_(handle, mode) {}

  ListenerFilterStatus onAccept() override {
    tasks_.start();
    return ListenerFilterStatus::StopIteration;
  }
  void onDestroy() override { tasks_.destroy(); }

private:
  PendingTaskOwner tasks_;
};

class PendingTaskListenerFactory
    : public PendingTaskFactory<PendingTaskFilter, ListenerFilter, ListenerFilterHandle,
                                ListenerFilterFactory, ListenerFilterConfigHandle> {
public:
  using PendingTaskFactory::PendingTaskFactory;
  void onDestroy() override { tasks_.destroyFactory(); }
};
using PendingTaskListenerConfigFactory =
    PendingTaskConfigFactory<PendingTaskListenerFactory, ListenerFilterFactory,
                             ListenerFilterConfigHandle, ListenerFilterConfigFactory>;

REGISTER_LISTENER_FILTER_CONFIG_FACTORY(PendingTaskListenerConfigFactory, "pending_task");

} // namespace DynamicModules
} // namespace Envoy
