#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/common/platform.h"
#include "envoy/common/pure.h"
#include "envoy/network/address.h"

#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Network {

// Connection tuple key for the sockhash. The layout must stay in sync with struct sock_key in
// `bpf/sockmap_kern.c` so user space registered sockets match the keys built by the `sock_ops`
// program.
struct SockKey {
  uint32_t sip4;
  uint32_t dip4;
  uint8_t family;
  uint8_t pad1;
  uint16_t pad2;
  uint32_t sport;
  uint32_t dport;
};

// Builds the sockhash key for a connected IPv4 socket from its local and peer addresses using the
// same convention as the `sock_ops` program. Returns false when either address is not IPv4.
bool buildSockKey(const Address::Instance& local, const Address::Instance& peer, SockKey& out);

// Half-open port range [start, end) in host byte order.
struct PortRange {
  uint32_t start;
  uint32_t end;
};

// Settings the datapath needs to load and attach the eBPF programs.
struct BpfDatapathConfig {
  std::string bpf_program_path;
  std::string cgroup_path;
  uint32_t sockhash_max_entries{0};
  // Whether user space registers the sockets Envoy accepts and connects into the sockhash.
  bool register_user_space_sockets{true};
  // Proxy listener port ranges that scope which connections the `sock_ops` program adds to the
  // sockhash. When non-empty, only a socket whose local or peer port falls in one of these ranges
  // is registered. When empty, every same-host connection in the cgroup is registered.
  std::vector<PortRange> accelerated_ports;
};

// `bpf_map_type` values of the maps user space writes. The libbpf build checks them against the
// kernel's enum, so this header needs no kernel header.
constexpr uint32_t BpfMapTypeArray = 2;
constexpr uint32_t BpfMapTypeSockhash = 18;

// Number of 64-bit words in the `envoy_accel_ports` bitmap, one bit per TCP port (0-65535). Must
// stay in sync with `ENVOY_PORT_BITMAP_WORDS` in `bpf/sockmap_kern.c`.
constexpr uint32_t AccelBitmapWords = 1024;

// Type, key and value sizes in bytes, and capacity of an eBPF map.
struct BpfMapLayout {
  uint32_t type;
  uint32_t key_size;
  uint32_t value_size;
  uint32_t max_entries;
};

// What user space needs from each map it writes. The type and sizes must be equal, where the sizes
// are those of the types user space writes, and `max_entries` is the fewest entries the map may
// hold. The loader sets the sockhash capacity from config before load.
constexpr BpfMapLayout SockhashLayout{BpfMapTypeSockhash, sizeof(SockKey), sizeof(int), 1};
constexpr BpfMapLayout AccelPortsLayout{BpfMapTypeArray, sizeof(uint32_t), sizeof(uint64_t),
                                        AccelBitmapWords};
constexpr BpfMapLayout AccelFilterLayout{BpfMapTypeArray, sizeof(uint32_t), sizeof(uint32_t), 1};

// Checks one map in the eBPF object against what user space needs from it. Returns an error that
// names the map and both layouts when the type or a size differs or the map holds too few entries.
absl::Status checkMapLayout(absl::string_view map_name, const BpfMapLayout& expected,
                            const BpfMapLayout& actual);

// Decides whether the loader can use an eBPF object from the layout of each map user space may
// write, where an absent layout means the object lacks the map. The sockhash is checked when user
// space registers sockets, and both allowlist maps when `accelerated_ports` is set, since only then
// does user space write them. An object whose maps differ can still load and attach. With another
// key size every entry user space writes misses the lookups the programs make. With another value
// size or a per-CPU map the kernel reads past or short of the value user space writes, since it
// copies the map's own value size, once per possible CPU for a per-CPU map. A wrong allowlist
// layout makes the `sock_ops` program scope the wrong ports. Returns an error that lists every
// checked map that is missing or does not match.
absl::Status checkObjectLayout(const BpfDatapathConfig& config,
                               const std::optional<BpfMapLayout>& sockhash,
                               const std::optional<BpfMapLayout>& ports,
                               const std::optional<BpfMapLayout>& filter);

// Registers connected sockets into the sockhash so the `sk_msg` program can redirect their
// payloads. Registration is best effort and never throws, so a failure leaves the socket on the
// standard datapath. The matching tuple key is removed when the socket closes so a later connection
// that reuses the tuple is not redirected into a stale entry.
class BpfDatapath {
public:
  virtual ~BpfDatapath() = default;

  virtual void registerSocket(os_fd_t fd, const Address::Instance& local,
                              const Address::Instance& peer) PURE;

  // Removes the tuple key for a connected socket from the sockhash. Best effort and never throws. A
  // missing key is not an error.
  virtual void unregisterSocket(const Address::Instance& local, const Address::Instance& peer) PURE;
};

using BpfDatapathSharedPtr = std::shared_ptr<BpfDatapath>;

// Creates the datapath from config. Returns nullptr when acceleration is disabled or the eBPF
// programs cannot be loaded or attached, in which case all sockets use the standard datapath.
BpfDatapathSharedPtr createBpfDatapath(const BpfDatapathConfig& config);

} // namespace Network
} // namespace Envoy
