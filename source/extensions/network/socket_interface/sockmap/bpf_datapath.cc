#include "source/extensions/network/socket_interface/sockmap/bpf_datapath.h"

#include <string>
#include <vector>

#include "envoy/common/platform.h"

#include "source/common/common/fmt.h"

#include "absl/strings/str_join.h"

namespace Envoy {
namespace Network {
namespace {

constexpr char SockhashName[] = "envoy_sockhash";
constexpr char AccelPortsName[] = "envoy_accel_ports";
constexpr char AccelFilterName[] = "envoy_accel_filter";

// Adds what is wrong with one map, if anything, to `problems`.
void checkMap(absl::string_view name, const BpfMapLayout& expected,
              const std::optional<BpfMapLayout>& actual, std::vector<std::string>& problems) {
  if (!actual.has_value()) {
    problems.push_back(fmt::format("eBPF map {} is missing", name));
    return;
  }
  const absl::Status status = checkMapLayout(name, expected, *actual);
  if (!status.ok()) {
    problems.emplace_back(status.message());
  }
}

} // namespace

bool buildSockKey(const Address::Instance& local, const Address::Instance& peer, SockKey& out) {
  const Address::Ip* local_ip = local.ip();
  const Address::Ip* peer_ip = peer.ip();
  if (local_ip == nullptr || peer_ip == nullptr) {
    return false;
  }
  if (local_ip->version() != Address::IpVersion::v4 ||
      peer_ip->version() != Address::IpVersion::v4) {
    return false;
  }
  // Addresses are already in network order. Ports are host order, so htons stores them network
  // order in the low 16 bits, matching the keys the `sock_ops` and `sk_msg` programs build.
  out.sip4 = local_ip->ipv4()->address();
  out.dip4 = peer_ip->ipv4()->address();
  // Fixed IPv4 tag that must match the value the sock_ops program writes.
  out.family = 1;
  out.pad1 = 0;
  out.pad2 = 0;
  out.sport = htons(local_ip->port());
  out.dport = htons(peer_ip->port());
  return true;
}

absl::Status checkMapLayout(absl::string_view map_name, const BpfMapLayout& expected,
                            const BpfMapLayout& actual) {
  if (actual.type == expected.type && actual.key_size == expected.key_size &&
      actual.value_size == expected.value_size && actual.max_entries >= expected.max_entries) {
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(
      fmt::format("eBPF map {} has type {}, key size {}, value size {} and max_entries {}, Envoy "
                  "needs type {}, key size {}, value size {} and max_entries of at least {}",
                  map_name, actual.type, actual.key_size, actual.value_size, actual.max_entries,
                  expected.type, expected.key_size, expected.value_size, expected.max_entries));
}

absl::Status checkObjectLayout(const BpfDatapathConfig& config,
                               const std::optional<BpfMapLayout>& sockhash,
                               const std::optional<BpfMapLayout>& ports,
                               const std::optional<BpfMapLayout>& filter) {
  std::vector<std::string> problems;
  if (config.register_user_space_sockets) {
    checkMap(SockhashName, SockhashLayout, sockhash, problems);
  }
  if (!config.accelerated_ports.empty()) {
    checkMap(AccelPortsName, AccelPortsLayout, ports, problems);
    checkMap(AccelFilterName, AccelFilterLayout, filter, problems);
  }
  if (problems.empty()) {
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(absl::StrJoin(problems, "; "));
}

} // namespace Network
} // namespace Envoy

#ifdef ENVOY_ENABLE_SOCKMAP

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cstdint>

#include "source/common/common/logger.h"
#include "source/common/common/utility.h"

namespace Envoy {
namespace Network {
namespace {

constexpr char SockOpsName[] = "envoy_sockops";
constexpr char SkMsgName[] = "envoy_sk_msg";

static_assert(BpfMapTypeArray == BPF_MAP_TYPE_ARRAY);
static_assert(BpfMapTypeSockhash == BPF_MAP_TYPE_SOCKHASH);

// Returns the layout libbpf parsed for a map before load, or nothing when the object lacks it.
std::optional<BpfMapLayout> mapLayout(const struct bpf_map* map) {
  if (map == nullptr) {
    return std::nullopt;
  }
  return BpfMapLayout{static_cast<uint32_t>(bpf_map__type(map)), bpf_map__key_size(map),
                      bpf_map__value_size(map), bpf_map__max_entries(map)};
}

// Loads the `sock_ops` and `sk_msg` programs through libbpf, attaches the `sk_msg` verdict to the
// sockhash and, when configured, the `sock_ops` program to a cgroup. Every registration is best
// effort.
class LibbpfDatapath : public BpfDatapath, public Logger::Loggable<Logger::Id::connection> {
public:
  static BpfDatapathSharedPtr create(const BpfDatapathConfig& config);

  LibbpfDatapath(struct bpf_object* obj, int sockhash_fd, int sk_msg_prog_fd, int sockops_prog_fd,
                 int cgroup_fd)
      : obj_(obj), sockhash_fd_(sockhash_fd), sk_msg_prog_fd_(sk_msg_prog_fd),
        sockops_prog_fd_(sockops_prog_fd), cgroup_fd_(cgroup_fd) {}
  LibbpfDatapath(const LibbpfDatapath&) = delete;
  LibbpfDatapath& operator=(const LibbpfDatapath&) = delete;

  ~LibbpfDatapath() override {
    bpf_prog_detach2(sk_msg_prog_fd_, sockhash_fd_, BPF_SK_MSG_VERDICT);
    if (cgroup_fd_ >= 0) {
      bpf_prog_detach2(sockops_prog_fd_, cgroup_fd_, BPF_CGROUP_SOCK_OPS);
      ::close(cgroup_fd_);
    }
    bpf_object__close(obj_);
  }

  void registerSocket(os_fd_t fd, const Address::Instance& local,
                      const Address::Instance& peer) override {
    SockKey key;
    if (!buildSockKey(local, peer, key)) {
      return;
    }
    int value = fd;
    // The loader checked the sockhash against these types.
    static_assert(sizeof(key) == SockhashLayout.key_size &&
                  sizeof(value) == SockhashLayout.value_size);
    if (bpf_map_update_elem(sockhash_fd_, &key, &value, BPF_ANY) != 0) {
      ENVOY_LOG(debug, "sockmap could not register fd {}: {}", fd, errorDetails(errno));
    }
  }

  void unregisterSocket(const Address::Instance& local, const Address::Instance& peer) override {
    SockKey key;
    if (!buildSockKey(local, peer, key)) {
      return;
    }
    // A missing key is expected when the socket was never registered or the kernel already evicted
    // it, so ENOENT is not logged.
    if (bpf_map_delete_elem(sockhash_fd_, &key) != 0 && errno != ENOENT) {
      ENVOY_LOG(debug, "sockmap could not unregister socket: {}", errorDetails(errno));
    }
  }

private:
  struct bpf_object* obj_;
  const int sockhash_fd_;
  const int sk_msg_prog_fd_;
  const int sockops_prog_fd_;
  const int cgroup_fd_;
};

BpfDatapathSharedPtr LibbpfDatapath::create(const BpfDatapathConfig& config) {
  struct bpf_object* obj = bpf_object__open_file(config.bpf_program_path.c_str(), nullptr);
  // Newer libbpf returns nullptr on failure while older releases return an error pointer.
  if (obj == nullptr || libbpf_get_error(obj) != 0) {
    ENVOY_LOG_MISC(warn, "sockmap could not open eBPF object {}", config.bpf_program_path);
    return nullptr;
  }

  struct bpf_map* map = bpf_object__find_map_by_name(obj, SockhashName);
  struct bpf_program* sk_msg = bpf_object__find_program_by_name(obj, SkMsgName);
  struct bpf_program* sockops = bpf_object__find_program_by_name(obj, SockOpsName);
  if (map == nullptr || sk_msg == nullptr || sockops == nullptr) {
    ENVOY_LOG_MISC(warn, "sockmap eBPF object is missing the expected programs or map");
    bpf_object__close(obj);
    return nullptr;
  }

  // Refuse before load an object whose maps differ from what user space writes, since it would
  // load and attach and then fail as `checkObjectLayout` describes. With `accelerated_ports` set,
  // an object without the allowlist maps is refused too, since it cannot scope registration.
  struct bpf_map* ports_map = bpf_object__find_map_by_name(obj, AccelPortsName);
  struct bpf_map* filter_map = bpf_object__find_map_by_name(obj, AccelFilterName);
  const absl::Status layout =
      checkObjectLayout(config, mapLayout(map), mapLayout(ports_map), mapLayout(filter_map));
  if (!layout.ok()) {
    ENVOY_LOG_MISC(warn,
                   "sockmap eBPF object {} does not match the maps Envoy writes, every socket uses "
                   "the standard datapath: {}",
                   config.bpf_program_path, layout.message());
    bpf_object__close(obj);
    return nullptr;
  }

  // A zero would make the kernel reject the sockhash. The proto enforces a minimum of one, so this
  // only guards a config built directly, keeping the placeholder rather than zeroing the map.
  if (config.sockhash_max_entries > 0) {
    bpf_map__set_max_entries(map, config.sockhash_max_entries);
  }

  if (bpf_object__load(obj) != 0) {
    ENVOY_LOG_MISC(warn, "sockmap could not load eBPF programs: {}", errorDetails(errno));
    bpf_object__close(obj);
    return nullptr;
  }

  // Populate the optional proxy-port allowlist so the `sock_ops` program only registers connections
  // whose local or peer port is in one of the configured ranges and leaves every other same-host
  // connection in the cgroup on the standard datapath. An empty list keeps the default of
  // registering every connection.
  if (!config.accelerated_ports.empty()) {
    // Set one bit per port covered by the ranges. The map is zero-initialized on load, so only the
    // non-zero words are pushed.
    std::array<uint64_t, AccelBitmapWords> bitmap{};
    for (const PortRange& range : config.accelerated_ports) {
      for (uint32_t port = range.start; port < range.end; ++port) {
        bitmap[port >> 6] |= uint64_t{1} << (port & 63);
      }
    }
    const int ports_fd = bpf_map__fd(ports_map);
    bool populated = true;
    for (uint32_t word = 0; word < AccelBitmapWords; ++word) {
      if (bitmap[word] == 0) {
        continue;
      }
      // The loader checked the bitmap map against these types.
      static_assert(sizeof(word) == AccelPortsLayout.key_size &&
                    sizeof(bitmap[word]) == AccelPortsLayout.value_size);
      if (bpf_map_update_elem(ports_fd, &word, &bitmap[word], BPF_ANY) != 0) {
        populated = false;
        break;
      }
    }
    // Enable the filter only after the whole bitmap is written. A partial bitmap would silently
    // drop application hops, so on failure the filter stays off and every same-host connection is
    // registered.
    const uint32_t zero = 0;
    const uint32_t enabled = 1;
    static_assert(sizeof(zero) == AccelFilterLayout.key_size &&
                  sizeof(enabled) == AccelFilterLayout.value_size);
    const int filter_fd = bpf_map__fd(filter_map);
    if (populated && bpf_map_update_elem(filter_fd, &zero, &enabled, BPF_ANY) == 0) {
      ENVOY_LOG_MISC(info, "sockmap acceleration scoped to {} proxy port range(s)",
                     config.accelerated_ports.size());
    } else {
      ENVOY_LOG_MISC(warn,
                     "sockmap could not populate the accelerated_ports allowlist, "
                     "registering all same-host hops in the cgroup: {}",
                     errorDetails(errno));
    }
  }

  const int sockhash_fd = bpf_map__fd(map);
  const int sk_msg_fd = bpf_program__fd(sk_msg);
  const int sockops_fd = bpf_program__fd(sockops);

  if (bpf_prog_attach(sk_msg_fd, sockhash_fd, BPF_SK_MSG_VERDICT, 0) != 0) {
    ENVOY_LOG_MISC(warn, "sockmap could not attach the sk_msg program: {}", errorDetails(errno));
    bpf_object__close(obj);
    return nullptr;
  }

  int cgroup_fd = -1;
  if (!config.cgroup_path.empty()) {
    cgroup_fd = ::open(config.cgroup_path.c_str(), O_RDONLY);
    if (cgroup_fd < 0) {
      ENVOY_LOG_MISC(warn,
                     "sockmap could not open cgroup {}, application hops will not be "
                     "accelerated: {}",
                     config.cgroup_path, errorDetails(errno));
    } else if (bpf_prog_attach(sockops_fd, cgroup_fd, BPF_CGROUP_SOCK_OPS, 0) != 0) {
      ENVOY_LOG_MISC(warn, "sockmap could not attach the sock_ops program: {}",
                     errorDetails(errno));
      ::close(cgroup_fd);
      cgroup_fd = -1;
    }
  }

  ENVOY_LOG_MISC(info, "sockmap acceleration enabled using {}", config.bpf_program_path);
  return std::make_shared<LibbpfDatapath>(obj, sockhash_fd, sk_msg_fd, sockops_fd, cgroup_fd);
}

} // namespace

BpfDatapathSharedPtr createBpfDatapath(const BpfDatapathConfig& config) {
  if (config.bpf_program_path.empty()) {
    ENVOY_LOG_MISC(info, "sockmap acceleration disabled, no bpf_program_path configured");
    return nullptr;
  }
  return LibbpfDatapath::create(config);
}

} // namespace Network
} // namespace Envoy

#else

#include "source/common/common/logger.h"

namespace Envoy {
namespace Network {

BpfDatapathSharedPtr createBpfDatapath(const BpfDatapathConfig& config) {
  if (!config.bpf_program_path.empty()) {
    ENVOY_LOG_MISC(
        warn, "sockmap acceleration was not compiled in but bpf_program_path is set, using the "
              "standard datapath");
  } else {
    ENVOY_LOG_MISC(debug, "sockmap acceleration was not compiled in, using the standard datapath");
  }
  return nullptr;
}

} // namespace Network
} // namespace Envoy

#endif
