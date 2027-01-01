#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>

#include "envoy/config/core/v3/socket_option.pb.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/dispatcher_thread_deletable.h"
#include "envoy/http/message.h"
#include "envoy/registry/registry.h"
#include "envoy/router/string_accessor.h"

#include "source/common/common/thread.h"
#include "source/common/common/utility.h"
#include "source/common/http/message_impl.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/upstream_socket_options_filter_state.h"
#include "source/common/network/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stats/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/stream_info/utility.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/clusters/common/logical_host.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/abi_context_accessors.h"
#include "source/extensions/dynamic_modules/abi_conversions.h"
#include "source/extensions/filters/network/dynamic_modules/filter.h"
#include "source/extensions/filters/network/dynamic_modules/filter_config.h"

// NOLINT(namespace-envoy)

namespace {

namespace AccessLog = Envoy::AccessLog;

using Envoy::MonotonicTime;
using Envoy::StringUtil;
using Envoy::Extensions::DynamicModules::ContextAccessor;
using Envoy::Extensions::DynamicModules::isValidModuleBuffer;
using Envoy::Extensions::DynamicModules::narrowToInt;
using Envoy::Extensions::DynamicModules::NetworkFilters::DynamicModuleNetworkFilter;
using Envoy::Extensions::DynamicModules::NetworkFilters::DynamicModuleNetworkFilterConfig;
using Envoy::Extensions::DynamicModules::NetworkFilters::DynamicModuleNetworkFilterConfigScheduler;
using Envoy::Extensions::DynamicModules::NetworkFilters::DynamicModuleNetworkFilterConfigTimer;
using Envoy::Extensions::DynamicModules::NetworkFilters::DynamicModuleNetworkFilterScheduler;
using Envoy::Extensions::DynamicModules::NetworkFilters::DynamicModuleNetworkFilterTimer;
namespace Buffer = Envoy::Buffer;
namespace Http = Envoy::Http;
namespace Network = Envoy::Network;
namespace Protobuf = Envoy::Protobuf;
namespace Router = Envoy::Router;
namespace Stats = Envoy::Stats;
namespace StreamInfo = Envoy::StreamInfo;
namespace Upstream = Envoy::Upstream;

using Envoy::Extensions::DynamicModules::MetricRegistry;

Network::ConnectionCloseType
toEnvoyCloseType(envoy_dynamic_module_type_network_connection_close_type close_type) {
  switch (close_type) {
  case envoy_dynamic_module_type_network_connection_close_type_FlushWrite:
    return Network::ConnectionCloseType::FlushWrite;
  case envoy_dynamic_module_type_network_connection_close_type_NoFlush:
    return Network::ConnectionCloseType::NoFlush;
  case envoy_dynamic_module_type_network_connection_close_type_FlushWriteAndDelay:
    return Network::ConnectionCloseType::FlushWriteAndDelay;
  case envoy_dynamic_module_type_network_connection_close_type_Abort:
    return Network::ConnectionCloseType::Abort;
  case envoy_dynamic_module_type_network_connection_close_type_AbortReset:
    return Network::ConnectionCloseType::AbortReset;
  }
  return Network::ConnectionCloseType::NoFlush;
}

// Helper to fill buffer chunks from a Buffer::Instance into a pre-allocated array.
void fillBufferChunks(const Buffer::Instance& buffer,
                      envoy_dynamic_module_type_envoy_buffer* result_buffer_vector) {
  Buffer::RawSliceVector raw_slices = buffer.getRawSlices();
  auto counter = 0;
  for (const auto& slice : raw_slices) {
    result_buffer_vector[counter].length = slice.len_;
    result_buffer_vector[counter].ptr = static_cast<char*>(slice.mem_);
    counter++;
  }
}

// Returns the mutable dynamic metadata struct for the namespace, creating it if absent. The
// connection stream info is always available while the filter is processing.
Protobuf::Struct*
getDynamicMetadataNamespace(envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
                            envoy_dynamic_module_type_module_buffer ns) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto& stream_info = filter->connection().streamInfo();
  auto* metadata = stream_info.dynamicMetadata().mutable_filter_metadata();
  absl::string_view namespace_view{ns.ptr, ns.length};
  auto metadata_namespace = metadata->find(namespace_view);
  if (metadata_namespace == metadata->end()) {
    metadata_namespace = metadata->emplace(namespace_view, Protobuf::Struct{}).first;
  }
  return &metadata_namespace->second;
}

// Returns the filter, or nullptr until the filter passes the new connection to the module, so that
// reports made earlier have no effect.
DynamicModuleNetworkFilter*
filterAcceptingReports(envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->newConnectionPassedToModule() ? filter : nullptr;
}

StreamInfo::UpstreamInfo& getOrCreateUpstreamInfo(DynamicModuleNetworkFilter& filter) {
  StreamInfo::StreamInfo& stream_info = filter.connection().streamInfo();
  std::shared_ptr<StreamInfo::UpstreamInfo> upstream_info = stream_info.upstreamInfo();
  if (upstream_info == nullptr) {
    upstream_info = std::make_shared<StreamInfo::UpstreamInfoImpl>();
    stream_info.setUpstreamInfo(upstream_info);
  }
  return *upstream_info;
}

Upstream::ThreadLocalCluster*
getThreadLocalCluster(DynamicModuleNetworkFilter& filter,
                      envoy_dynamic_module_type_module_buffer cluster_name) {
  if (!isValidModuleBuffer(cluster_name)) {
    return nullptr;
  }
  return filter.getFilterConfig().cluster_manager_.getThreadLocalCluster(
      absl::string_view(cluster_name.ptr, cluster_name.length));
}

// Returns nullptr if the port is above 65535 or the address buffer does not hold an IP address
// written without brackets.
Network::Address::InstanceConstSharedPtr
parseIpAddressAndPort(envoy_dynamic_module_type_module_buffer address, uint32_t port) {
  if (!isValidModuleBuffer(address) || port > std::numeric_limits<uint16_t>::max()) {
    return nullptr;
  }
  return Network::Utility::parseInternetAddressNoThrow(std::string(address.ptr, address.length),
                                                       static_cast<uint16_t>(port));
}

std::optional<StreamInfo::DetectedCloseType>
toEnvoyDetectedCloseType(envoy_dynamic_module_type_detected_close_type close_type) {
  switch (close_type) {
  case envoy_dynamic_module_type_detected_close_type_Normal:
    return StreamInfo::DetectedCloseType::Normal;
  case envoy_dynamic_module_type_detected_close_type_LocalReset:
    return StreamInfo::DetectedCloseType::LocalReset;
  case envoy_dynamic_module_type_detected_close_type_RemoteReset:
    return StreamInfo::DetectedCloseType::RemoteReset;
  }
  return std::nullopt;
}

// Moves the front slice of `buffer` to the caller. A slice with its own storage moves without a
// copy, and one backed by a buffer fragment is copied.
// extractMutableFrontSlice() runs the slice's drain trackers and credits its memory account first,
// so the slice that leaves refers to nothing else and can be freed on any thread. The out
// parameters are checked before the slice leaves, so a bad call loses no bytes.
bool takeFrontSlice(Buffer::Instance* buffer,
                    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr* slice_out,
                    envoy_dynamic_module_type_network_filter_buffer_slice_data* data) {
  if (buffer == nullptr || slice_out == nullptr || data == nullptr || buffer->length() == 0) {
    return false;
  }
  Buffer::SliceDataPtr slice = buffer->extractMutableFrontSlice();
  // A drain also releases the zero-length fragments that now lead the buffer, such as the one the
  // HTTP/1 codec adds to count a written response, and once the buffer is empty no later take
  // reaches them. A drain of no bytes releases only those.
  buffer->drain(0);
  const absl::Span<uint8_t> bytes = slice->getMutableData();
  data->ptr = reinterpret_cast<char*>(bytes.data());
  data->length = bytes.size();
  *slice_out = slice.release();
  return true;
}

// A hand-back lends a range only when it is at least this long and at least a quarter of the
// slice's bytes, and copies it otherwise. A lent range keeps its slice's whole allocation alive,
// yet it never coalesces with its neighbors, no memory account is charged for it, and a watermark
// counts only its bytes, so a short range would pin far more memory than Envoy counts. For a 16 KiB
// socket or TLS read slab a lent range pins at most four times its length. A slice that was partly
// drained before the take has more allocation behind it than its bytes, and can pin more.
constexpr size_t MinBufferSliceHandBackLength = 4096;

// Lends a range of a slice the module handed back to a buffer without a copy. The buffer calls
// done() once, when it releases the range, which may be after the filter is gone, and done() frees
// the slice with the fragment. The slice refers to nothing else, so that is safe on any thread.
class HandedBackSliceFragment : public Buffer::BufferFragment {
public:
  HandedBackSliceFragment(Buffer::SliceDataPtr slice, absl::Span<const uint8_t> range)
      : slice_(std::move(slice)), range_(range) {}

  // Buffer::BufferFragment
  const void* data() const override { return range_.data(); }
  size_t size() const override { return range_.size(); }
  void done() override { delete this; }

private:
  const Buffer::SliceDataPtr slice_;
  const absl::Span<const uint8_t> range_;
};

// Adds bytes [offset, offset + length) of a slice the module took to `buffer` and takes ownership
// of the slice, whose bytes outside the range are freed with it. It returns false, and leaves the
// slice with the module, when the slice is null or the range is not inside it, so a bad call loses
// no bytes.
bool addHandedBackSlice(Buffer::Instance& buffer,
                        envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice,
                        size_t offset, size_t length) {
  if (slice == nullptr) {
    return false;
  }
  auto* slice_data = static_cast<Buffer::SliceData*>(slice);
  const absl::Span<const uint8_t> bytes = slice_data->getImmutableData();
  if (offset > bytes.size() || length > bytes.size() - offset) {
    return false;
  }
  Buffer::SliceDataPtr owned(slice_data);
  const absl::Span<const uint8_t> range = bytes.subspan(offset, length);
  // A quarter rounded up, so a range is lent only when it is at least a quarter of the bytes.
  if (length >= std::max(MinBufferSliceHandBackLength, (bytes.size() + 3) / 4)) {
    buffer.addBufferFragment(*new HandedBackSliceFragment(std::move(owned), range));
  } else {
    buffer.add(range.data(), range.size());
  }
  return true;
}

// A hand-back runs the rest of the filter chain, which holds this filter only once the filter has
// passed the new connection to the module, and runs no filter once the connection is no longer
// open. A filter that is being destroyed is refused before its connection is read, since the
// connection may be going away by then, and so is one without read callbacks, through which the
// connection is read. Outside that window a hand-back returns false, so the slice stays with the
// module.
bool acceptsHandBack(DynamicModuleNetworkFilter& filter) {
  return !filter.isDestroyed() && filter.newConnectionPassedToModule() &&
         filter.readCallbacks() != nullptr &&
         filter.connection().state() == Network::Connection::State::Open;
}

} // namespace

extern "C" {

size_t envoy_dynamic_module_callback_network_filter_get_read_buffer_size(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentReadBuffer();

  if (buffer == nullptr) {
    return 0;
  }
  return buffer->length();
}

size_t envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks_size(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentReadBuffer();
  if (buffer == nullptr) {
    return 0;
  }
  return buffer->getRawSlices(std::nullopt).size();
}

bool envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result_buffer_vector) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentReadBuffer();
  if (buffer == nullptr) {
    return false;
  }

  fillBufferChunks(*buffer, result_buffer_vector);
  return true;
}

size_t envoy_dynamic_module_callback_network_filter_get_write_buffer_size(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentWriteBuffer();
  if (buffer == nullptr) {
    return 0;
  }
  return buffer->length();
}

size_t envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks_size(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentWriteBuffer();

  if (buffer == nullptr) {
    return 0;
  }
  return buffer->getRawSlices(std::nullopt).size();
}

bool envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result_buffer_vector) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentWriteBuffer();

  if (buffer == nullptr) {
    return false;
  }

  fillBufferChunks(*buffer, result_buffer_vector);
  return true;
}

bool envoy_dynamic_module_callback_network_filter_drain_read_buffer(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, size_t length) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentReadBuffer();
  if (buffer != nullptr && length > 0) {
    buffer->drain(std::min(static_cast<uint64_t>(length), buffer->length()));
    return true;
  }
  return false;
}

bool envoy_dynamic_module_callback_network_filter_drain_write_buffer(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, size_t length) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentWriteBuffer();
  if (buffer != nullptr && length > 0) {
    buffer->drain(std::min(static_cast<uint64_t>(length), buffer->length()));
    return true;
  }
  return false;
}

bool envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr* slice,
    envoy_dynamic_module_type_network_filter_buffer_slice_data* data) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return takeFrontSlice(filter->currentReadBuffer(), slice, data);
}

bool envoy_dynamic_module_callback_network_filter_take_write_buffer_front_slice(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr* slice,
    envoy_dynamic_module_type_network_filter_buffer_slice_data* data) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return takeFrontSlice(filter->currentWriteBuffer(), slice, data);
}

void envoy_dynamic_module_callback_network_filter_buffer_slice_delete(
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice) {
  delete static_cast<Buffer::SliceData*>(slice);
}

bool envoy_dynamic_module_callback_network_filter_prepend_read_buffer(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentReadBuffer();
  if (buffer != nullptr && data.ptr != nullptr && data.length > 0) {
    buffer->prepend(absl::string_view(data.ptr, data.length));
    return true;
  }
  return false;
}

bool envoy_dynamic_module_callback_network_filter_append_read_buffer(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentReadBuffer();
  if (buffer != nullptr && data.ptr != nullptr && data.length > 0) {
    buffer->add(data.ptr, data.length);
    return true;
  }
  return false;
}

bool envoy_dynamic_module_callback_network_filter_prepend_write_buffer(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentWriteBuffer();
  if (buffer != nullptr && data.ptr != nullptr && data.length > 0) {
    buffer->prepend(absl::string_view(data.ptr, data.length));
    return true;
  }
  return false;
}

bool envoy_dynamic_module_callback_network_filter_append_write_buffer(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::Instance* buffer = filter->currentWriteBuffer();
  if (buffer != nullptr && data.ptr != nullptr && data.length > 0) {
    buffer->add(data.ptr, data.length);
    return true;
  }
  return false;
}

void envoy_dynamic_module_callback_network_filter_write(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::OwnedImpl buffer;
  if (data.ptr != nullptr && data.length > 0) {
    buffer.add(data.ptr, data.length);
  }
  if (buffer.length() > 0 || end_stream) {
    filter->connection().write(buffer, end_stream);
  }
}

void envoy_dynamic_module_callback_network_filter_inject_read_data(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    return;
  }
  Buffer::OwnedImpl buffer;
  if (data.ptr != nullptr && data.length > 0) {
    buffer.add(data.ptr, data.length);
  }
  filter->readCallbacks()->injectReadDataToFilterChain(buffer, end_stream);
}

void envoy_dynamic_module_callback_network_filter_inject_write_data(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->writeCallbacks() == nullptr) {
    return;
  }
  Buffer::OwnedImpl buffer;
  if (data.ptr != nullptr && data.length > 0) {
    buffer.add(data.ptr, data.length);
  }
  filter->writeCallbacks()->injectWriteDataToFilterChain(buffer, end_stream);
}

bool envoy_dynamic_module_callback_network_filter_inject_read_buffer_slice(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice, size_t offset,
    size_t length, bool end_stream) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::OwnedImpl buffer;
  if (filter->readCallbacks() == nullptr || !acceptsHandBack(*filter) ||
      !addHandedBackSlice(buffer, slice, offset, length)) {
    return false;
  }
  filter->readCallbacks()->injectReadDataToFilterChain(buffer, end_stream);
  return true;
}

bool envoy_dynamic_module_callback_network_filter_inject_write_buffer_slice(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr slice, size_t offset,
    size_t length, bool end_stream) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  Buffer::OwnedImpl buffer;
  if (filter->writeCallbacks() == nullptr || !acceptsHandBack(*filter) ||
      !addHandedBackSlice(buffer, slice, offset, length)) {
    return false;
  }
  filter->writeCallbacks()->injectWriteDataToFilterChain(buffer, end_stream);
  return true;
}

void envoy_dynamic_module_callback_network_filter_continue_reading(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() != nullptr) {
    filter->readCallbacks()->continueReading();
  }
}

void envoy_dynamic_module_callback_network_filter_close(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_network_connection_close_type close_type) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  filter->connection().close(toEnvoyCloseType(close_type), "dynamic_module_close");
}

uint64_t envoy_dynamic_module_callback_network_filter_get_connection_id(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->connection().id();
}

bool envoy_dynamic_module_callback_network_filter_get_remote_address(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto& address = filter->connection().connectionInfoProvider().remoteAddress();

  if (address == nullptr || address->ip() == nullptr) {
    *address_out = {nullptr, 0};
    *port_out = 0;
    return false;
  }

  const std::string& addr_str = address->ip()->addressAsString();
  *address_out = {addr_str.data(), addr_str.size()};
  *port_out = address->ip()->port();
  return true;
}

bool envoy_dynamic_module_callback_network_filter_get_local_address(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto& address = filter->connection().connectionInfoProvider().localAddress();

  if (address == nullptr || address->ip() == nullptr) {
    *address_out = {nullptr, 0};
    *port_out = 0;
    return false;
  }

  const std::string& addr_str = address->ip()->addressAsString();
  *address_out = {addr_str.data(), addr_str.size()};
  *port_out = address->ip()->port();
  return true;
}

bool envoy_dynamic_module_callback_network_filter_is_ssl(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto ssl = filter->connection().ssl();
  return ssl != nullptr;
}

void envoy_dynamic_module_callback_network_filter_disable_close(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, bool disabled) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() != nullptr) {
    filter->readCallbacks()->disableClose(disabled);
  }
}

void envoy_dynamic_module_callback_network_filter_close_with_details(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_network_connection_close_type close_type,
    envoy_dynamic_module_type_module_buffer details) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  absl::string_view details_view = (details.ptr != nullptr && details.length > 0)
                                       ? absl::string_view(details.ptr, details.length)
                                       : "dynamic_module_close";
  filter->connection().streamInfo().setConnectionTerminationDetails(details_view);
  filter->connection().close(toEnvoyCloseType(close_type), details_view);
}

bool envoy_dynamic_module_callback_network_filter_get_requested_server_name(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const absl::string_view sni = filter->connection().connectionInfoProvider().requestedServerName();

  if (sni.empty()) {
    result_out->ptr = nullptr;
    result_out->length = 0;
    return false;
  }

  result_out->ptr = const_cast<char*>(sni.data());
  result_out->length = sni.size();
  return true;
}

bool envoy_dynamic_module_callback_network_filter_get_direct_remote_address(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto& address =
      filter->connection().streamInfo().downstreamAddressProvider().directRemoteAddress();

  if (address == nullptr || address->ip() == nullptr) {
    address_out->ptr = nullptr;
    address_out->length = 0;
    *port_out = 0;
    return false;
  }

  const std::string& addr_str = address->ip()->addressAsString();
  address_out->ptr = const_cast<char*>(addr_str.c_str());
  address_out->length = addr_str.size();
  *port_out = address->ip()->port();
  return true;
}

size_t envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans_size(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto ssl = filter->connection().ssl();
  if (!ssl) {
    return 0;
  }

  return ssl->uriSanPeerCertificate().size();
}

bool envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto ssl = filter->connection().ssl();
  if (!ssl) {
    return false;
  }

  const auto& uri_sans = ssl->uriSanPeerCertificate();
  // Populate the pre-allocated array. Module is responsible for allocating the correct size.
  for (size_t i = 0; i < uri_sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(uri_sans[i].data());
    sans_out[i].length = uri_sans[i].size();
  }
  return true;
}

size_t envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans_size(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto ssl = filter->connection().ssl();
  if (!ssl) {
    return 0;
  }

  return ssl->dnsSansPeerCertificate().size();
}

bool envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* sans_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto ssl = filter->connection().ssl();
  if (!ssl) {
    return false;
  }

  const auto& dns_sans = ssl->dnsSansPeerCertificate();
  // Populate the pre-allocated array. Module is responsible for allocating the correct size.
  for (size_t i = 0; i < dns_sans.size(); ++i) {
    sans_out[i].ptr = const_cast<char*>(dns_sans[i].data());
    sans_out[i].length = dns_sans[i].size();
  }
  return true;
}

bool envoy_dynamic_module_callback_network_filter_get_ssl_subject(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  const auto ssl = filter->connection().ssl();
  if (!ssl) {
    result_out->ptr = nullptr;
    result_out->length = 0;
    return false;
  }

  const std::string& subject = ssl->subjectPeerCertificate();
  result_out->ptr = const_cast<char*>(subject.data());
  result_out->length = subject.size();
  return true;
}

bool envoy_dynamic_module_callback_network_set_filter_state_bytes(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return ContextAccessor::setFilterStateBytes(
      filter->connection().streamInfo(), absl::string_view(key.ptr, key.length),
      absl::string_view(value.ptr, value.length), StreamInfo::FilterState::LifeSpan::Connection);
}

bool envoy_dynamic_module_callback_network_get_filter_state_bytes(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* value_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto& stream_info = filter->connection().streamInfo();

  absl::string_view key_view(key.ptr, key.length);
  auto filter_state = stream_info.filterState()->getDataReadOnly<Router::StringAccessor>(key_view);
  if (!filter_state) {
    return false;
  }

  absl::string_view str = filter_state->asString();
  value_out->ptr = const_cast<char*>(str.data());
  value_out->length = str.size();
  return true;
}

bool envoy_dynamic_module_callback_network_set_filter_state_typed(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return ContextAccessor::setFilterStateTyped(
      filter->connection().streamInfo(), absl::string_view(key.ptr, key.length),
      absl::string_view(value.ptr, value.length), StreamInfo::FilterState::LifeSpan::Connection);
}

bool envoy_dynamic_module_callback_network_get_filter_state_typed(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* value_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto& stream_info = filter->connection().streamInfo();

  absl::string_view key_view(key.ptr, key.length);
  const auto* object = stream_info.filterState()->getDataReadOnlyGeneric(key_view);
  if (object == nullptr) {
    return false;
  }

  auto serialized = object->serializeAsString();
  if (!serialized.has_value()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "filter state object for key '{}' does not support serialization",
                        key_view);
    return false;
  }

  // Append to the scratch so consecutive getter calls in the same hook stay valid until the hook
  // returns.
  filter->filter_state_scratch_.push_back(std::move(serialized.value()));
  const std::string& stored = filter->filter_state_scratch_.back();
  value_out->ptr = const_cast<char*>(stored.data());
  value_out->length = stored.size();
  return true;
}

void envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  ContextAccessor::setDynamicMetadataString(
      filter->connection().streamInfo(),
      absl::string_view(filter_namespace.ptr, filter_namespace.length),
      absl::string_view(key.ptr, key.length), absl::string_view(value.ptr, value.length));
}

bool envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* value_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto& stream_info = filter->connection().streamInfo();

  std::string namespace_str(filter_namespace.ptr, filter_namespace.length);
  std::string key_str(key.ptr, key.length);

  const auto& metadata_map = stream_info.dynamicMetadata().filter_metadata();
  auto namespace_it = metadata_map.find(namespace_str);
  if (namespace_it == metadata_map.end()) {
    return false;
  }

  const auto& fields = namespace_it->second.fields();
  auto field_it = fields.find(key_str);
  if (field_it == fields.end()) {
    return false;
  }

  if (!field_it->second.has_string_value()) {
    return false;
  }

  const auto& value = field_it->second.string_value();
  value_out->ptr = const_cast<char*>(value.data());
  value_out->length = value.size();
  return true;
}

void envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer key, double value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  ContextAccessor::setDynamicMetadataNumber(
      filter->connection().streamInfo(),
      absl::string_view(filter_namespace.ptr, filter_namespace.length),
      absl::string_view(key.ptr, key.length), value);
}

bool envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer key, double* result) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto& stream_info = filter->connection().streamInfo();

  std::string namespace_str(filter_namespace.ptr, filter_namespace.length);
  std::string key_str(key.ptr, key.length);

  const auto& metadata_map = stream_info.dynamicMetadata().filter_metadata();
  auto namespace_it = metadata_map.find(namespace_str);
  if (namespace_it == metadata_map.end()) {
    return false;
  }

  const auto& fields = namespace_it->second.fields();
  auto field_it = fields.find(key_str);
  if (field_it == fields.end()) {
    return false;
  }

  if (!field_it->second.has_number_value()) {
    return false;
  }

  *result = field_it->second.number_value();
  return true;
}

void envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer key, bool value) {
  auto* metadata_namespace = getDynamicMetadataNamespace(filter_envoy_ptr, filter_namespace);
  absl::string_view key_view(key.ptr, key.length);
  Protobuf::Struct metadata_value;
  (*metadata_value.mutable_fields())[key_view].set_bool_value(value);
  metadata_namespace->MergeFrom(metadata_value);
}

bool envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer key, bool* result) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto& stream_info = filter->connection().streamInfo();

  std::string namespace_str(filter_namespace.ptr, filter_namespace.length);
  std::string key_str(key.ptr, key.length);

  const auto& metadata_map = stream_info.dynamicMetadata().filter_metadata();
  auto namespace_it = metadata_map.find(namespace_str);
  if (namespace_it == metadata_map.end()) {
    return false;
  }

  const auto& fields = namespace_it->second.fields();
  auto field_it = fields.find(key_str);
  if (field_it == fields.end()) {
    return false;
  }

  if (!field_it->second.has_bool_value()) {
    return false;
  }

  *result = field_it->second.bool_value();
  return true;
}

void envoy_dynamic_module_callback_network_set_dynamic_metadata_string_batch(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    const envoy_dynamic_module_type_module_key_value_pair* entries, size_t entries_size) {
  if (entries_size == 0) {
    // An empty batch is a no-op and must not create the namespace.
    return;
  }
  auto* metadata_namespace = getDynamicMetadataNamespace(filter_envoy_ptr, filter_namespace);
  Protobuf::Struct metadata_value;
  auto* fields = metadata_value.mutable_fields();
  for (size_t i = 0; i < entries_size; i++) {
    const auto& entry = entries[i];
    absl::string_view key_view(entry.key_ptr, entry.key_length);
    absl::string_view value_view(entry.value_ptr, entry.value_length);
    (*fields)[key_view].set_string_value(value_view);
  }
  metadata_namespace->MergeFrom(metadata_value);
}

bool envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer serialized_struct) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (!isValidModuleBuffer(filter_namespace) || !isValidModuleBuffer(serialized_struct)) {
    return false;
  }
  return ContextAccessor::setDynamicMetadataStruct(
      filter->connection().streamInfo(),
      absl::string_view(filter_namespace.ptr, filter_namespace.length),
      absl::string_view(serialized_struct.ptr, serialized_struct.length));
}

bool envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer filter_namespace,
    envoy_dynamic_module_type_module_buffer serialized_any) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (!isValidModuleBuffer(filter_namespace) || !isValidModuleBuffer(serialized_any)) {
    return false;
  }
  return ContextAccessor::setDynamicTypedMetadata(
      filter->connection().streamInfo(),
      absl::string_view(filter_namespace.ptr, filter_namespace.length),
      absl::string_view(serialized_any.ptr, serialized_any.length));
}

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_network_filter_http_callout(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, uint64_t* callout_id_out,
    envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, uint64_t timeout_milliseconds) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);

  // Build the request message.
  Http::RequestMessagePtr message = std::make_unique<Http::RequestMessageImpl>();

  // Add headers.
  for (size_t i = 0; i < headers_size; i++) {
    const auto& header = headers[i];
    message->headers().addCopy(
        Http::LowerCaseString(std::string(header.key_ptr, header.key_length)),
        std::string(header.value_ptr, header.value_length));
  }

  // Add body if present.
  if (body.length > 0 && body.ptr != nullptr) {
    message->body().add(body.ptr, body.length);
  }

  // Validate required headers.
  if (message->headers().Method() == nullptr || message->headers().Path() == nullptr ||
      message->headers().Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }

  // Send the callout.
  return filter->sendHttpCallout(callout_id_out, std::string(cluster_name.ptr, cluster_name.length),
                                 std::move(message), timeout_milliseconds);
}

namespace {

Network::UpstreamSocketOptionsFilterState*
ensureUpstreamSocketOptionsFilterState(DynamicModuleNetworkFilter& filter) {
  auto filter_state_shared = filter.connection().streamInfo().filterState();
  StreamInfo::FilterState& filter_state = *filter_state_shared;
  const bool has_options = filter_state.hasData<Network::UpstreamSocketOptionsFilterState>(
      Network::UpstreamSocketOptionsFilterState::key());
  if (!has_options) {
    filter_state.setData(Network::UpstreamSocketOptionsFilterState::key(),
                         std::make_unique<Network::UpstreamSocketOptionsFilterState>(),
                         StreamInfo::FilterState::LifeSpan::Connection);
  }
  return filter_state.getDataMutable<Network::UpstreamSocketOptionsFilterState>(
      Network::UpstreamSocketOptionsFilterState::key());
}

envoy::config::core::v3::SocketOption::SocketState
mapSocketState(envoy_dynamic_module_type_socket_option_state state) {
  switch (state) {
  case envoy_dynamic_module_type_socket_option_state_Prebind:
    return envoy::config::core::v3::SocketOption::STATE_PREBIND;
  case envoy_dynamic_module_type_socket_option_state_Bound:
    return envoy::config::core::v3::SocketOption::STATE_BOUND;
  case envoy_dynamic_module_type_socket_option_state_Listening:
    return envoy::config::core::v3::SocketOption::STATE_LISTENING;
  }
  return envoy::config::core::v3::SocketOption::STATE_PREBIND;
}

bool validateSocketState(envoy_dynamic_module_type_socket_option_state state) {
  return state == envoy_dynamic_module_type_socket_option_state_Prebind ||
         state == envoy_dynamic_module_type_socket_option_state_Bound ||
         state == envoy_dynamic_module_type_socket_option_state_Listening;
}

} // namespace

void envoy_dynamic_module_callback_network_set_socket_option_int(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, int64_t level,
    int64_t name, envoy_dynamic_module_type_socket_option_state state, int64_t value) {
  ASSERT(validateSocketState(state));

  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);

  const auto level_int = narrowToInt(level);
  const auto name_int = narrowToInt(name);
  const auto value_int = narrowToInt(value);
  if (!level_int.has_value() || !name_int.has_value() || !value_int.has_value()) {
    return;
  }

  auto* upstream_options = ensureUpstreamSocketOptionsFilterState(*filter);
  auto option = std::make_shared<Network::SocketOptionImpl>(
      mapSocketState(state), Network::SocketOptionName(*level_int, *name_int, ""), *value_int);
  Network::Socket::OptionsSharedPtr option_list = std::make_shared<Network::Socket::Options>();
  option_list->push_back(option);
  upstream_options->addOption(option_list);

  filter->storeSocketOptionInt(level, name, state, value);
}

void envoy_dynamic_module_callback_network_set_socket_option_bytes(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, int64_t level,
    int64_t name, envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_module_buffer value) {
  ASSERT(validateSocketState(state));

  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);

  const auto level_int = narrowToInt(level);
  const auto name_int = narrowToInt(name);
  if (!level_int.has_value() || !name_int.has_value()) {
    return;
  }

  auto* upstream_options = ensureUpstreamSocketOptionsFilterState(*filter);
  absl::string_view value_view(value.ptr, value.length);
  auto option = std::make_shared<Network::SocketOptionImpl>(
      mapSocketState(state), Network::SocketOptionName(*level_int, *name_int, ""), value_view);
  Network::Socket::OptionsSharedPtr option_list = std::make_shared<Network::Socket::Options>();
  option_list->push_back(option);
  upstream_options->addOption(option_list);

  filter->storeSocketOptionBytes(level, name, state, value_view);
}

bool envoy_dynamic_module_callback_network_get_socket_option_int(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, int64_t level,
    int64_t name, envoy_dynamic_module_type_socket_option_state state, int64_t* value_out) {
  if (value_out == nullptr || !validateSocketState(state)) {
    return false;
  }
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->tryGetSocketOptionInt(level, name, state, *value_out);
}

bool envoy_dynamic_module_callback_network_get_socket_option_bytes(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, int64_t level,
    int64_t name, envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_envoy_buffer* value_out) {
  if (value_out == nullptr || !validateSocketState(state)) {
    return false;
  }
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  absl::string_view value_view;
  if (!filter->tryGetSocketOptionBytes(level, name, state, value_view)) {
    return false;
  }
  value_out->ptr = value_view.data();
  value_out->length = value_view.size();
  return true;
}

size_t envoy_dynamic_module_callback_network_get_socket_options_size(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->socketOptionCount();
}

void envoy_dynamic_module_callback_network_get_socket_options(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_socket_option* options_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  size_t options_written = 0;
  filter->copySocketOptions(options_out, filter->socketOptionCount(), options_written);
}

// -----------------------------------------------------------------------------
// Metrics Callbacks
// -----------------------------------------------------------------------------

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_define_counter(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, size_t* counter_id_ptr) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  Stats::StatName main_stat_name =
      config->metrics().statNamePool().add(absl::string_view(name.ptr, name.length));
  Stats::Counter& c =
      Stats::Utility::counterFromStatNames(config->metrics().scope(), {main_stat_name});
  *counter_id_ptr = config->metrics().addCounter(MetricRegistry::CounterHandle(c));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_increment_counter(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, size_t id,
    uint64_t value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto counter = filter->getFilterConfig().metrics().getCounterById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  counter->add(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_define_gauge(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, size_t* gauge_id_ptr) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  Stats::StatName main_stat_name =
      config->metrics().statNamePool().add(absl::string_view(name.ptr, name.length));
  Stats::Gauge& g = Stats::Utility::gaugeFromStatNames(config->metrics().scope(), {main_stat_name},
                                                       Stats::Gauge::ImportMode::Accumulate);
  *gauge_id_ptr = config->metrics().addGauge(MetricRegistry::GaugeHandle(g));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_network_filter_set_gauge(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, size_t id,
    uint64_t value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto gauge = filter->getFilterConfig().metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->set(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_increment_gauge(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, size_t id,
    uint64_t value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto gauge = filter->getFilterConfig().metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->increase(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_decrement_gauge(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, size_t id,
    uint64_t value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto gauge = filter->getFilterConfig().metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->decrease(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_define_histogram(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name, size_t* histogram_id_ptr) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  if (config->stat_creation_frozen_) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  Stats::StatName main_stat_name =
      config->metrics().statNamePool().add(absl::string_view(name.ptr, name.length));
  Stats::Histogram& h = Stats::Utility::histogramFromStatNames(
      config->metrics().scope(), {main_stat_name}, Stats::Histogram::Unit::Unspecified);
  *histogram_id_ptr = config->metrics().addHistogram(MetricRegistry::HistogramHandle(h));
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_record_histogram_value(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, size_t id,
    uint64_t value) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto histogram = filter->getFilterConfig().metrics().getHistogramById(id);
  if (!histogram.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  histogram->recordValue(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_increment_counter(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  auto counter = config->metrics().getCounterById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  counter->add(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_increment_gauge(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  auto gauge = config->metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->increase(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_decrement_gauge(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  auto gauge = config->metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->decrease(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_set_gauge(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  auto gauge = config->metrics().getGaugeById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  gauge->set(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_network_filter_config_record_histogram_value(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr config_envoy_ptr, size_t id,
    uint64_t value) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(config_envoy_ptr);
  auto histogram = config->metrics().getHistogramById(id);
  if (!histogram.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  histogram->recordValue(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

// -----------------------------------------------------------------------------
// Upstream Host Access Callbacks
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer cluster_name, uint32_t priority, size_t* total_count,
    size_t* healthy_count, size_t* degraded_count) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto* tl_cluster = filter->getFilterConfig().cluster_manager_.getThreadLocalCluster(
      absl::string_view(cluster_name.ptr, cluster_name.length));
  if (tl_cluster == nullptr) {
    return false;
  }
  const auto& priority_set = tl_cluster->prioritySet();
  if (priority >= priority_set.hostSetsPerPriority().size()) {
    return false;
  }
  const auto& host_set = priority_set.hostSetsPerPriority()[priority];
  if (host_set == nullptr) {
    return false;
  }
  if (total_count != nullptr) {
    *total_count = host_set->hosts().size();
  }
  if (healthy_count != nullptr) {
    *healthy_count = host_set->healthyHosts().size();
  }
  if (degraded_count != nullptr) {
    *degraded_count = host_set->degradedHosts().size();
  }
  return true;
}

bool envoy_dynamic_module_callback_network_filter_get_upstream_host_address(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* address_out, uint32_t* port_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    address_out->ptr = nullptr;
    address_out->length = 0;
    *port_out = 0;
    return false;
  }

  const auto host = filter->readCallbacks()->upstreamHost();
  if (host == nullptr) {
    address_out->ptr = nullptr;
    address_out->length = 0;
    *port_out = 0;
    return false;
  }

  const auto& address = host->address();
  if (address == nullptr || address->ip() == nullptr) {
    address_out->ptr = nullptr;
    address_out->length = 0;
    *port_out = 0;
    return false;
  }

  const std::string& addr_str = address->ip()->addressAsString();
  address_out->ptr = const_cast<char*>(addr_str.data());
  address_out->length = addr_str.size();
  *port_out = address->ip()->port();
  return true;
}

bool envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* hostname_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    hostname_out->ptr = nullptr;
    hostname_out->length = 0;
    return false;
  }

  const auto host = filter->readCallbacks()->upstreamHost();
  if (host == nullptr) {
    hostname_out->ptr = nullptr;
    hostname_out->length = 0;
    return false;
  }

  const std::string& hostname = host->hostname();
  if (hostname.empty()) {
    hostname_out->ptr = nullptr;
    hostname_out->length = 0;
    return false;
  }

  hostname_out->ptr = const_cast<char*>(hostname.data());
  hostname_out->length = hostname.size();
  return true;
}

bool envoy_dynamic_module_callback_network_filter_get_upstream_host_cluster(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* cluster_name_out) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    cluster_name_out->ptr = nullptr;
    cluster_name_out->length = 0;
    return false;
  }

  const auto host = filter->readCallbacks()->upstreamHost();
  if (host == nullptr) {
    cluster_name_out->ptr = nullptr;
    cluster_name_out->length = 0;
    return false;
  }

  const std::string& cluster_name = host->cluster().name();
  cluster_name_out->ptr = const_cast<char*>(cluster_name.data());
  cluster_name_out->length = cluster_name.size();
  return true;
}

bool envoy_dynamic_module_callback_network_filter_has_upstream_host(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    return false;
  }

  return filter->readCallbacks()->upstreamHost() != nullptr;
}

uint64_t envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    return 0;
  }
  const auto upstream = filter->connection().streamInfo().upstreamInfo();
  if (!upstream || !upstream->upstreamConnectionId().has_value()) {
    return 0;
  }
  return upstream->upstreamConnectionId().value();
}

// -----------------------------------------------------------------------------
// Stream Info Reporting Callbacks
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_network_filter_set_upstream_host(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_buffer address, uint32_t port) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  Upstream::ThreadLocalCluster* cluster = getThreadLocalCluster(*filter, cluster_name);
  if (cluster == nullptr) {
    return false;
  }
  Network::Address::InstanceConstSharedPtr host_address = parseIpAddressAndPort(address, port);
  if (host_address == nullptr) {
    return false;
  }

  Upstream::HostDescriptionConstSharedPtr host;
  // The member reference is valid only while this snapshot is held.
  const Upstream::HostLookupMapConstSharedPtr hosts = cluster->prioritySet().crossPriorityHostMap();
  if (const Upstream::HostSharedPtr& member = hosts->findHost(host_address->asString());
      member != nullptr) {
    // A logical host can change its address, so the host is pinned to the given one.
    host = std::make_shared<Upstream::RealHostDescription>(host_address, member);
  } else {
    auto created = Upstream::HostDescriptionImpl::create(
        cluster->info(), "", host_address, nullptr, nullptr,
        std::make_shared<const envoy::config::core::v3::Locality>(),
        envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0);
    if (!created.ok()) {
      // LCOV_EXCL_START
      IS_ENVOY_BUG(
          absl::StrCat("Failed to create the upstream host: ", created.status().message()));
      return false;
      // LCOV_EXCL_STOP
    }
    host = std::move(created.value());
  }

  filter->readCallbacks()->upstreamHost(host);
  StreamInfo::UpstreamInfo& upstream_info = getOrCreateUpstreamInfo(*filter);
  upstream_info.addUpstreamHostAttempted(host);
  upstream_info.setUpstreamHost(std::move(host));
  upstream_info.setUpstreamRemoteAddress(host_address);
  filter->connection().streamInfo().setUpstreamClusterInfo(cluster->info());
  return true;
}

bool envoy_dynamic_module_callback_network_filter_set_upstream_cluster(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer cluster_name) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  Upstream::ThreadLocalCluster* cluster = getThreadLocalCluster(*filter, cluster_name);
  if (cluster == nullptr) {
    return false;
  }
  filter->connection().streamInfo().setUpstreamClusterInfo(cluster->info());
  return true;
}

bool envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer address, uint32_t port) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  Network::Address::InstanceConstSharedPtr local_address = parseIpAddressAndPort(address, port);
  if (local_address == nullptr) {
    return false;
  }
  getOrCreateUpstreamInfo(*filter).setUpstreamLocalAddress(local_address);
  return true;
}

bool envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer reason) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  if (!isValidModuleBuffer(reason)) {
    return false;
  }
  getOrCreateUpstreamInfo(*filter).setUpstreamTransportFailureReason(
      absl::string_view(reason.ptr, reason.length));
  return true;
}

bool envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer reason) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  if (!isValidModuleBuffer(reason)) {
    return false;
  }
  getOrCreateUpstreamInfo(*filter).setUpstreamLocalCloseReason(
      absl::string_view(reason.ptr, reason.length));
  return true;
}

bool envoy_dynamic_module_callback_network_filter_set_upstream_detected_close_type(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_detected_close_type close_type) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  const std::optional<StreamInfo::DetectedCloseType> detected_close_type =
      toEnvoyDetectedCloseType(close_type);
  if (!detected_close_type.has_value()) {
    return false;
  }
  getOrCreateUpstreamInfo(*filter).setUpstreamDetectedCloseType(*detected_close_type);
  return true;
}

bool envoy_dynamic_module_callback_network_filter_set_upstream_request_attempt_count(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, uint32_t attempt_count) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  filter->connection().streamInfo().setAttemptCount(attempt_count);
  return true;
}

bool envoy_dynamic_module_callback_network_filter_record_upstream_timing(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_upstream_timing_event event) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  const MonotonicTime now = filter->connection().dispatcher().timeSource().monotonicTime();
  // Most UpstreamTiming setters assert that they run once, so the fields are written directly.
  const auto timing = [filter]() -> StreamInfo::UpstreamTiming& {
    return getOrCreateUpstreamInfo(*filter).upstreamTiming();
  };
  switch (event) {
  case envoy_dynamic_module_type_upstream_timing_event_ConnectStart:
    timing().upstream_connect_start_ = now;
    return true;
  case envoy_dynamic_module_type_upstream_timing_event_ConnectComplete:
    timing().upstream_connect_complete_ = now;
    return true;
  case envoy_dynamic_module_type_upstream_timing_event_HandshakeComplete:
    timing().upstream_handshake_complete_ = now;
    return true;
  case envoy_dynamic_module_type_upstream_timing_event_FirstByteSent:
    timing().first_upstream_tx_byte_sent_ = now;
    return true;
  case envoy_dynamic_module_type_upstream_timing_event_LastByteSent:
    timing().last_upstream_tx_byte_sent_ = now;
    return true;
  case envoy_dynamic_module_type_upstream_timing_event_FirstByteReceived:
    timing().first_upstream_rx_byte_received_ = now;
    return true;
  case envoy_dynamic_module_type_upstream_timing_event_LastByteReceived:
    timing().last_upstream_rx_byte_received_ = now;
    return true;
  }
  return false;
}

bool envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, uint64_t bytes_received,
    uint64_t bytes_sent) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  const StreamInfo::BytesMeterSharedPtr& meter =
      filter->connection().streamInfo().getUpstreamBytesMeter();
  if (meter == nullptr) {
    return false;
  }
  meter->addWireBytesReceived(bytes_received);
  meter->addWireBytesSent(bytes_sent);
  return true;
}

bool envoy_dynamic_module_callback_network_filter_add_downstream_wire_bytes(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, uint64_t bytes_received,
    uint64_t bytes_sent) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  StreamInfo::StreamInfo& stream_info = filter->connection().streamInfo();
  if (stream_info.getDownstreamBytesMeter() == nullptr) {
    stream_info.setDownstreamBytesMeter(std::make_shared<StreamInfo::BytesMeter>());
  }
  const StreamInfo::BytesMeterSharedPtr& meter = stream_info.getDownstreamBytesMeter();
  meter->addWireBytesReceived(bytes_received);
  meter->addWireBytesSent(bytes_sent);
  return true;
}

bool envoy_dynamic_module_callback_network_filter_set_response_flag(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_response_flag flag) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  if (static_cast<uint32_t>(flag) > StreamInfo::CoreResponseFlag::LastFlag) {
    return false;
  }
  filter->connection().streamInfo().setResponseFlag(
      StreamInfo::ResponseFlag(static_cast<StreamInfo::CoreResponseFlag>(flag)));
  return true;
}

bool envoy_dynamic_module_callback_network_filter_add_custom_flag(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer flag) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  if (!isValidModuleBuffer(flag)) {
    return false;
  }
  const absl::string_view flag_view(flag.ptr, flag.length);
  // The stream info asserts that a custom flag has no whitespace and is not a response flag.
  if (flag_view.empty() || StringUtil::hasEmptySpace(flag_view) ||
      StreamInfo::ResponseFlagUtils::responseFlagsMap().contains(flag_view)) {
    return false;
  }
  filter->connection().streamInfo().addCustomFlag(flag_view);
  return true;
}

// -----------------------------------------------------------------------------
// Access Log Callbacks
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_network_filter_flush_access_log(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_access_log_type access_log_type) {
  DynamicModuleNetworkFilter* filter = filterAcceptingReports(filter_envoy_ptr);
  if (filter == nullptr) {
    return false;
  }
  switch (access_log_type) {
  case envoy_dynamic_module_type_access_log_type_TcpUpstreamConnected:
    filter->flushAccessLog(AccessLog::AccessLogType::TcpUpstreamConnected);
    return true;
  case envoy_dynamic_module_type_access_log_type_TcpPeriodic:
    filter->flushAccessLog(AccessLog::AccessLogType::TcpPeriodic);
    return true;
  default:
    return false;
  }
}

// -----------------------------------------------------------------------------
// StartTLS Support Callbacks
// -----------------------------------------------------------------------------

bool envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    return false;
  }

  return filter->readCallbacks()->connection().startSecureTransport();
}

bool envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    return false;
  }

  return filter->readCallbacks()->startUpstreamSecureTransport();
}

// -----------------------------------------------------------------------------
// Connection State and Flow Control Callbacks
// -----------------------------------------------------------------------------

namespace {

envoy_dynamic_module_type_network_connection_state
toAbiConnectionState(Network::Connection::State state) {
  switch (state) {
  case Network::Connection::State::Open:
    return envoy_dynamic_module_type_network_connection_state_Open;
  case Network::Connection::State::Closing:
    return envoy_dynamic_module_type_network_connection_state_Closing;
  case Network::Connection::State::Closed:
    return envoy_dynamic_module_type_network_connection_state_Closed;
  }
  return envoy_dynamic_module_type_network_connection_state_Closed;
}

envoy_dynamic_module_type_network_read_disable_status
toAbiReadDisableStatus(Network::Connection::ReadDisableStatus status) {
  switch (status) {
  case Network::Connection::ReadDisableStatus::NoTransition:
    return envoy_dynamic_module_type_network_read_disable_status_NoTransition;
  case Network::Connection::ReadDisableStatus::StillReadDisabled:
    return envoy_dynamic_module_type_network_read_disable_status_StillReadDisabled;
  case Network::Connection::ReadDisableStatus::TransitionedToReadEnabled:
    return envoy_dynamic_module_type_network_read_disable_status_TransitionedToReadEnabled;
  case Network::Connection::ReadDisableStatus::TransitionedToReadDisabled:
    return envoy_dynamic_module_type_network_read_disable_status_TransitionedToReadDisabled;
  }
  return envoy_dynamic_module_type_network_read_disable_status_NoTransition;
}

} // namespace

envoy_dynamic_module_type_network_connection_state
envoy_dynamic_module_callback_network_filter_get_connection_state(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return toAbiConnectionState(filter->connection().state());
}

envoy_dynamic_module_type_network_read_disable_status
envoy_dynamic_module_callback_network_filter_read_disable(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, bool disable) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  auto status = filter->connection().readDisable(disable);
  return toAbiReadDisableStatus(status);
}

bool envoy_dynamic_module_callback_network_filter_read_enabled(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->connection().readEnabled();
}

bool envoy_dynamic_module_callback_network_filter_is_half_close_enabled(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->connection().isHalfCloseEnabled();
}

void envoy_dynamic_module_callback_network_filter_enable_half_close(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, bool enabled) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  filter->connection().enableHalfClose(enabled);
}

uint32_t envoy_dynamic_module_callback_network_filter_get_buffer_limit(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->connection().bufferLimit();
}

void envoy_dynamic_module_callback_network_filter_set_buffer_limits(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, uint32_t limit) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  filter->connection().setBufferLimits(limit);
}

bool envoy_dynamic_module_callback_network_filter_above_high_watermark(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->connection().aboveHighWatermark();
}

bool envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr, uint64_t* length) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  if (filter->readCallbacks() == nullptr) {
    return false;
  }
  const std::optional<uint64_t> buffered = filter->connection().writeBufferLength();
  if (!buffered.has_value()) {
    return false;
  }
  *length = *buffered;
  return true;
}

bool envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->enableWriteBufferDrainedEvents();
}

// -----------------------------------------------------------------------------
// Network filter scheduler callbacks.
// -----------------------------------------------------------------------------

envoy_dynamic_module_type_network_filter_scheduler_module_ptr
envoy_dynamic_module_callback_network_filter_scheduler_new(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return new DynamicModuleNetworkFilterScheduler(filter->ensureSchedulerTarget());
}

void envoy_dynamic_module_callback_network_filter_scheduler_delete(
    envoy_dynamic_module_type_network_filter_scheduler_module_ptr scheduler_module_ptr) {
  delete static_cast<DynamicModuleNetworkFilterScheduler*>(scheduler_module_ptr);
}

void envoy_dynamic_module_callback_network_filter_scheduler_commit(
    envoy_dynamic_module_type_network_filter_scheduler_module_ptr scheduler_module_ptr,
    uint64_t event_id) {
  auto* scheduler = static_cast<DynamicModuleNetworkFilterScheduler*>(scheduler_module_ptr);
  scheduler->commit(event_id);
}

envoy_dynamic_module_type_network_filter_timer_module_ptr
envoy_dynamic_module_callback_network_filter_timer_new(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return static_cast<void*>(filter->createTimer());
}

void envoy_dynamic_module_callback_network_filter_timer_enable(
    envoy_dynamic_module_type_network_filter_timer_module_ptr timer_ptr,
    uint64_t delay_milliseconds) {
  auto* timer = static_cast<DynamicModuleNetworkFilterTimer*>(timer_ptr);
  // A timer of a destroyed filter stays disarmed.
  if (timer->detached()) {
    return;
  }
  // Keeps a huge delay from overflowing the signed time arithmetic of the dispatcher.
  constexpr uint64_t max_delay_milliseconds =
      std::chrono::milliseconds(std::chrono::hours(24 * 365)).count();
  timer->timer().enableTimer(
      std::chrono::milliseconds(std::min(delay_milliseconds, max_delay_milliseconds)));
}

void envoy_dynamic_module_callback_network_filter_timer_disable(
    envoy_dynamic_module_type_network_filter_timer_module_ptr timer_ptr) {
  static_cast<DynamicModuleNetworkFilterTimer*>(timer_ptr)->timer().disableTimer();
}

bool envoy_dynamic_module_callback_network_filter_timer_enabled(
    envoy_dynamic_module_type_network_filter_timer_module_ptr timer_ptr) {
  auto* timer = static_cast<DynamicModuleNetworkFilterTimer*>(timer_ptr);
  return !timer->detached() && timer->timer().enabled();
}

void envoy_dynamic_module_callback_network_filter_timer_delete(
    envoy_dynamic_module_type_network_filter_timer_module_ptr timer_ptr) {
  // The underlying `Event::Timer` is removed from the worker dispatcher's timer list in its
  // destructor, which is only safe on that worker thread. Guard explicitly since the
  // ASSERT-based thread check is compiled out under NDEBUG.
  if (Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_network_filter_timer_delete must be called on a "
                 "worker thread");
    return;
  }
  auto* timer = static_cast<DynamicModuleNetworkFilterTimer*>(timer_ptr);
  if (timer->requestDelete()) {
    delete timer;
  }
}

envoy_dynamic_module_type_network_filter_config_scheduler_module_ptr
envoy_dynamic_module_callback_network_filter_config_scheduler_new(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr filter_config_envoy_ptr) {
  auto* filter_config = static_cast<DynamicModuleNetworkFilterConfig*>(filter_config_envoy_ptr);
  return new DynamicModuleNetworkFilterConfigScheduler(filter_config->scheduler_target_);
}

envoy_dynamic_module_type_network_filter_config_timer_module_ptr
envoy_dynamic_module_callback_network_filter_config_timer_new(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr filter_config_envoy_ptr) {
  auto* config = static_cast<DynamicModuleNetworkFilterConfig*>(filter_config_envoy_ptr);
  // The wrapper is allocated first so the callback can capture its stable heap address.
  auto* timer_wrapper = new DynamicModuleNetworkFilterConfigTimer(config->weak_from_this(),
                                                                  config->main_thread_dispatcher_);
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_network_filter_config_timer_new must be called on "
                 "the main thread");
    return static_cast<void*>(timer_wrapper);
  }
  timer_wrapper->setTimer(config->main_thread_dispatcher_.createTimer(
      [weak_config = config->weak_from_this(), timer_wrapper]() {
        // Released last, when the callback returns. If it is the last reference, that runs the
        // config's destroy hook, which may delete this timer, so nothing below may run after it.
        auto config_shared = weak_config.lock();
        if (config_shared == nullptr || timer_wrapper->inactive() ||
            config_shared->in_module_config_ == nullptr ||
            config_shared->on_network_filter_config_timer_fired_ == nullptr) {
          return;
        }
        timer_wrapper->beginFiring();
        config_shared->on_network_filter_config_timer_fired_(config_shared.get(),
                                                             config_shared->in_module_config_,
                                                             static_cast<void*>(timer_wrapper));
        if (timer_wrapper->endFiring()) {
          delete timer_wrapper;
        }
      }));
  return static_cast<void*>(timer_wrapper);
}

void envoy_dynamic_module_callback_network_filter_config_timer_enable(
    envoy_dynamic_module_type_network_filter_config_timer_module_ptr timer_ptr,
    uint64_t delay_milliseconds) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_network_filter_config_timer_enable must be called "
                 "on the main thread");
    return;
  }
  auto* timer = static_cast<DynamicModuleNetworkFilterConfigTimer*>(timer_ptr);
  // A timer of a destroyed config, or one a worker deleted, stays disarmed.
  if (timer->inactive() || !timer->timer().has_value()) {
    return;
  }
  // Keeps a huge delay from overflowing the signed time arithmetic of the dispatcher.
  constexpr uint64_t max_delay_milliseconds =
      std::chrono::milliseconds(std::chrono::hours(24 * 365)).count();
  timer->timer()->enableTimer(
      std::chrono::milliseconds(std::min(delay_milliseconds, max_delay_milliseconds)));
}

void envoy_dynamic_module_callback_network_filter_config_timer_disable(
    envoy_dynamic_module_type_network_filter_config_timer_module_ptr timer_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_network_filter_config_timer_disable must be "
                 "called on the main thread");
    return;
  }
  auto timer = static_cast<DynamicModuleNetworkFilterConfigTimer*>(timer_ptr)->timer();
  if (timer.has_value()) {
    timer->disableTimer();
  }
}

bool envoy_dynamic_module_callback_network_filter_config_timer_enabled(
    envoy_dynamic_module_type_network_filter_config_timer_module_ptr timer_ptr) {
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_network_filter_config_timer_enabled must be "
                 "called on the main thread");
    return false;
  }
  auto* wrapper = static_cast<DynamicModuleNetworkFilterConfigTimer*>(timer_ptr);
  auto timer = wrapper->timer();
  return !wrapper->inactive() && timer.has_value() && timer->enabled();
}

namespace {

// Frees a config timer that a worker thread deleted. The main dispatcher destroys this on the main
// thread and, unlike a posted callback, also when it shuts down after its loop has exited. It also
// decides whether a fired hook is running, which only the main thread can know.
class ConfigTimerMainThreadDeletion : public Envoy::Event::DispatcherThreadDeletable {
public:
  explicit ConfigTimerMainThreadDeletion(DynamicModuleNetworkFilterConfigTimer* timer)
      : timer_(timer) {}
  ~ConfigTimerMainThreadDeletion() override {
    if (timer_->requestDelete()) {
      delete timer_;
    }
  }

private:
  DynamicModuleNetworkFilterConfigTimer* const timer_;
};

} // namespace

void envoy_dynamic_module_callback_network_filter_config_timer_delete(
    envoy_dynamic_module_type_network_filter_config_timer_module_ptr timer_ptr) {
  auto* timer = static_cast<DynamicModuleNetworkFilterConfigTimer*>(timer_ptr);
  // The underlying `Event::Timer` is removed from the main thread dispatcher's timer list in its
  // destructor, which is only safe on that thread. A config can be released by a worker thread, so
  // the deletion is handed to the main thread from there.
  if (!Envoy::Thread::MainThread::isMainOrTestThread()) {
    // A fire that is already due must not reach the module, which considers the timer gone.
    timer->markDeletedOffMainThread();
    timer->mainThreadDispatcher().deleteInDispatcherThread(
        std::make_unique<ConfigTimerMainThreadDeletion>(timer));
    return;
  }
  if (timer->requestDelete()) {
    delete timer;
  }
}

void envoy_dynamic_module_callback_network_filter_config_scheduler_delete(
    envoy_dynamic_module_type_network_filter_config_scheduler_module_ptr scheduler_module_ptr) {
  delete static_cast<DynamicModuleNetworkFilterConfigScheduler*>(scheduler_module_ptr);
}

void envoy_dynamic_module_callback_network_filter_config_scheduler_commit(
    envoy_dynamic_module_type_network_filter_config_scheduler_module_ptr scheduler_module_ptr,
    uint64_t event_id) {
  auto* scheduler = static_cast<DynamicModuleNetworkFilterConfigScheduler*>(scheduler_module_ptr);
  scheduler->commit(event_id);
}

// -----------------------------------------------------------------------------
// Load Shed Point ABI Callbacks
// -----------------------------------------------------------------------------

envoy_dynamic_module_type_load_shed_point_envoy_ptr
envoy_dynamic_module_callback_network_filter_config_get_load_shed_point(
    envoy_dynamic_module_type_network_filter_config_envoy_ptr filter_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name) {
  auto* filter_config = static_cast<DynamicModuleNetworkFilterConfig*>(filter_config_envoy_ptr);
  if (!filter_config->load_shed_point_provider_.has_value()) {
    return nullptr;
  }
  return filter_config->load_shed_point_provider_->getLoadShedPoint(
      absl::string_view(name.ptr, name.length));
}

// -----------------------------------------------------------------------------
// Misc ABI Callbacks
// -----------------------------------------------------------------------------

uint32_t envoy_dynamic_module_callback_network_filter_get_worker_index(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return filter->workerIndex();
}

bool envoy_dynamic_module_callback_network_filter_get_attribute_string(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return ContextAccessor::getAttributeString(filter->connection().streamInfo(), attribute_id,
                                             result);
}

bool envoy_dynamic_module_callback_network_filter_get_attribute_int(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id, uint64_t* result) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return ContextAccessor::getAttributeInt(filter->connection().streamInfo(), attribute_id, result);
}

bool envoy_dynamic_module_callback_network_filter_get_attribute_bool(
    envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id, bool* result) {
  auto* filter = static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr);
  return ContextAccessor::getAttributeBool(filter->connection().streamInfo(), attribute_id, result);
}

} // extern "C"
