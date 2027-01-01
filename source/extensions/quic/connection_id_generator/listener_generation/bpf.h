#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include "envoy/common/exception.h"
#include "envoy/common/platform.h"
#include "envoy/common/pure.h"

#include "source/extensions/quic/connection_id_generator/listener_generation/scoped_fd.h"

#include "absl/status/statusor.h"
#include "absl/types/span.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {

class Bpf {
public:
  struct Object {
    ScopedFd program_;
    std::vector<ScopedFd> maps_;
  };

  struct Pin {
    std::filesystem::path name_;
    os_fd_t fd_;
  };

  virtual ~Bpf() = default;

  virtual absl::StatusOr<Object> loadObject(absl::Span<const uint8_t> object,
                                            const char* program_name,
                                            absl::Span<const char* const> map_names) PURE;
  virtual absl::StatusOr<ScopedFd>
  createReuseportSockArray(uint32_t max_entries, uint32_t value_size, const char* name) PURE;
  virtual absl::Status mapLookup(os_fd_t map_fd, absl::Span<const uint8_t> key,
                                 absl::Span<uint8_t> value) PURE;
  virtual absl::Status mapUpdate(os_fd_t map_fd, absl::Span<const uint8_t> key,
                                 absl::Span<const uint8_t> value) PURE;
  virtual absl::Status pin(os_fd_t fd, const std::filesystem::path& path) PURE;
  virtual absl::Status pinAll(const std::filesystem::path& dir, absl::Span<const Pin> pins) PURE;
  virtual absl::StatusOr<ScopedFd> getPinned(const std::filesystem::path& path) PURE;
  virtual absl::Status unpin(const std::filesystem::path& path) PURE;

  template <class T> static absl::Span<uint8_t> mutableBytes(T& value) {
    return {reinterpret_cast<uint8_t*>(&value), sizeof(T)};
  }

  template <class T> static absl::Span<const uint8_t> bytes(const T& value) {
    return {reinterpret_cast<const uint8_t*>(&value), sizeof(T)};
  }

  template <class Value, class Key> absl::StatusOr<Value> lookup(os_fd_t map_fd, const Key& key) {
    Value value{};
    RETURN_IF_NOT_OK(mapLookup(map_fd, bytes(key), mutableBytes(value)));
    return value;
  }

  template <class Key, class Value>
  absl::Status update(os_fd_t map_fd, const Key& key, const Value& value) {
    return mapUpdate(map_fd, bytes(key), bytes(value));
  }
};

using BpfPtr = std::unique_ptr<Bpf>;

class BpfImpl : public Bpf {
public:
  absl::StatusOr<Object> loadObject(absl::Span<const uint8_t> object, const char* program_name,
                                    absl::Span<const char* const> map_names) override;
  absl::StatusOr<ScopedFd> createReuseportSockArray(uint32_t max_entries, uint32_t value_size,
                                                    const char* name) override;
  absl::Status mapLookup(os_fd_t map_fd, absl::Span<const uint8_t> key,
                         absl::Span<uint8_t> value) override;
  absl::Status mapUpdate(os_fd_t map_fd, absl::Span<const uint8_t> key,
                         absl::Span<const uint8_t> value) override;
  absl::Status pin(os_fd_t fd, const std::filesystem::path& path) override;
  absl::Status pinAll(const std::filesystem::path& dir, absl::Span<const Pin> pins) override;
  absl::StatusOr<ScopedFd> getPinned(const std::filesystem::path& path) override;
  absl::Status unpin(const std::filesystem::path& path) override;
};

} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
