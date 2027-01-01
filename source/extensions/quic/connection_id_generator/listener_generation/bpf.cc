#include "source/extensions/quic/connection_id_generator/listener_generation/bpf.h"

#include <cerrno>
#include <filesystem>
#include <string>

#include "envoy/common/exception.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/common/cleanup.h"

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#if defined(SO_ATTACH_REUSEPORT_EBPF) && defined(__linux__)
#define ENVOY_EBPF_SUPPORTED
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <unistd.h>
#endif

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {

#ifdef ENVOY_EBPF_SUPPORTED

absl::StatusOr<Bpf::Object> BpfImpl::loadObject(absl::Span<const uint8_t> object_data,
                                                const char* program_name,
                                                absl::Span<const char* const> map_names) {
  bpf_object* object = bpf_object__open_mem(object_data.data(), object_data.size(), nullptr);
  if (object == nullptr) {
    return absl::ErrnoToStatus(errno, "bpf_object__open_mem");
  }
  // The program and the maps outlive the object through the duplicated fds.
  Cleanup close_object([object]() { bpf_object__close(object); });
  const auto duplicate = [](int fd) -> absl::StatusOr<ScopedFd> {
    const Api::SysCallSocketResult result = Api::OsSysCallsSingleton::get().duplicate(fd);
    if (result.return_value_ < 0) {
      return absl::ErrnoToStatus(result.errno_, "dup");
    }
    return ScopedFd(result.return_value_);
  };

  if (bpf_object__load(object) < 0) {
    return absl::ErrnoToStatus(errno, "bpf_object__load");
  }

  Object loaded;
  const bpf_program* program = bpf_object__find_program_by_name(object, program_name);
  if (program == nullptr) {
    return absl::NotFoundError(absl::StrCat("no program ", program_name));
  }
  absl::StatusOr<ScopedFd> program_fd = duplicate(bpf_program__fd(program));
  RETURN_IF_NOT_OK_REF(program_fd.status());
  loaded.program_ = std::move(*program_fd);
  for (const char* map_name : map_names) {
    const bpf_map* map = bpf_object__find_map_by_name(object, map_name);
    if (map == nullptr) {
      return absl::NotFoundError(absl::StrCat("no map ", map_name));
    }
    absl::StatusOr<ScopedFd> map_fd = duplicate(bpf_map__fd(map));
    RETURN_IF_NOT_OK_REF(map_fd.status());
    loaded.maps_.push_back(std::move(*map_fd));
  }
  return loaded;
}

absl::StatusOr<ScopedFd> BpfImpl::createReuseportSockArray(uint32_t max_entries,
                                                           uint32_t value_size, const char* name) {
  bpf_map_create_opts opts{};
  opts.sz = sizeof(opts);
  ScopedFd fd(bpf_map_create(BPF_MAP_TYPE_REUSEPORT_SOCKARRAY, name, sizeof(uint32_t), value_size,
                             max_entries, &opts));
  if (!fd.isValid()) {
    return absl::ErrnoToStatus(errno, "bpf_map_create");
  }
  return fd;
}

absl::Status BpfImpl::mapLookup(os_fd_t map_fd, absl::Span<const uint8_t> key,
                                absl::Span<uint8_t> value) {
  if (bpf_map_lookup_elem(map_fd, key.data(), value.data()) < 0) {
    return absl::ErrnoToStatus(errno, "bpf_map_lookup_elem");
  }
  return absl::OkStatus();
}

absl::Status BpfImpl::mapUpdate(os_fd_t map_fd, absl::Span<const uint8_t> key,
                                absl::Span<const uint8_t> value) {
  if (bpf_map_update_elem(map_fd, key.data(), value.data(), BPF_ANY) < 0) {
    return absl::ErrnoToStatus(errno, "bpf_map_update_elem");
  }
  return absl::OkStatus();
}

absl::Status BpfImpl::pin(os_fd_t fd, const std::filesystem::path& path) {
  if (bpf_obj_pin(fd, path.c_str()) < 0) {
    return absl::ErrnoToStatus(errno, absl::StrCat("bpf_obj_pin ", path.string()));
  }
  return absl::OkStatus();
}

absl::Status BpfImpl::pinAll(const std::filesystem::path& dir, absl::Span<const Pin> pins) {
  std::error_code ec;
  std::filesystem::create_directories(dir.parent_path(), ec);
  if (ec) {
    return absl::InternalError(
        fmt::format("creating {}: {}", dir.parent_path().string(), ec.message()));
  }

  // The pins are made in a private directory that is renamed into place.
  std::filesystem::path tmp = dir;
  tmp += absl::StrCat("_tmp_", ::getpid());
  std::filesystem::remove_all(tmp, ec);
  std::filesystem::create_directory(tmp, ec);
  if (ec) {
    return absl::InternalError(fmt::format("creating {}: {}", tmp.string(), ec.message()));
  }
  Cleanup remove_tmp([&tmp]() {
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
  });

  for (const Pin& pin_entry : pins) {
    RETURN_IF_NOT_OK(pin(pin_entry.fd_, tmp / pin_entry.name_));
  }
  std::filesystem::rename(tmp, dir, ec);
  if (ec == std::errc::file_exists || ec == std::errc::directory_not_empty) {
    return absl::AlreadyExistsError(fmt::format("{} is already pinned", dir.string()));
  }
  if (ec) {
    return absl::InternalError(
        fmt::format("renaming {} to {}: {}", tmp.string(), dir.string(), ec.message()));
  }
  remove_tmp.cancel();
  return absl::OkStatus();
}

absl::StatusOr<ScopedFd> BpfImpl::getPinned(const std::filesystem::path& path) {
  ScopedFd fd(bpf_obj_get(path.c_str()));
  if (!fd.isValid()) {
    return absl::ErrnoToStatus(errno, absl::StrCat("bpf_obj_get ", path.string()));
  }
  return fd;
}

absl::Status BpfImpl::unpin(const std::filesystem::path& path) {
  // Moved away first, so that an interrupted removal leaves no partial pins at path.
  std::filesystem::path tmp = path;
  tmp += absl::StrCat("_unpin_", ::getpid());
  std::error_code ec;
  std::filesystem::rename(path, tmp, ec);
  if (ec == std::errc::no_such_file_or_directory) {
    return absl::OkStatus();
  }
  if (ec) {
    return absl::InternalError(
        fmt::format("renaming {} to {}: {}", path.string(), tmp.string(), ec.message()));
  }
  std::filesystem::remove_all(tmp, ec);
  if (ec) {
    return absl::InternalError(fmt::format("removing {}: {}", tmp.string(), ec.message()));
  }
  return absl::OkStatus();
}

#else

namespace {

absl::Status unsupported() {
  return absl::UnimplementedError("eBPF is not supported on this platform");
}

} // namespace

absl::StatusOr<Bpf::Object> BpfImpl::loadObject(absl::Span<const uint8_t>, const char*,
                                                absl::Span<const char* const>) {
  return unsupported();
}

absl::StatusOr<ScopedFd> BpfImpl::createReuseportSockArray(uint32_t, uint32_t, const char*) {
  return unsupported();
}

absl::Status BpfImpl::mapLookup(os_fd_t, absl::Span<const uint8_t>, absl::Span<uint8_t>) {
  return unsupported();
}

absl::Status BpfImpl::mapUpdate(os_fd_t, absl::Span<const uint8_t>, absl::Span<const uint8_t>) {
  return unsupported();
}

absl::Status BpfImpl::pin(os_fd_t, const std::filesystem::path&) { return unsupported(); }

absl::Status BpfImpl::pinAll(const std::filesystem::path&, absl::Span<const Pin>) {
  return unsupported();
}

absl::StatusOr<ScopedFd> BpfImpl::getPinned(const std::filesystem::path&) { return unsupported(); }

absl::Status BpfImpl::unpin(const std::filesystem::path&) { return unsupported(); }

#endif

} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
