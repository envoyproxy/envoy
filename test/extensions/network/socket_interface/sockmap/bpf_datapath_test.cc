#include <cstddef>
#include <cstring>
#include <optional>

#include "envoy/common/platform.h"

#include "source/common/network/address_impl.h"
#include "source/extensions/network/socket_interface/sockmap/bpf_datapath.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Network {
namespace {

TEST(BuildSockKey, Ipv4MapsTupleAndConvertsPorts) {
  Address::Ipv4Instance local("1.2.3.4", 1111);
  Address::Ipv4Instance peer("5.6.7.8", 2222);

  SockKey key;
  ASSERT_TRUE(buildSockKey(local, peer, key));

  EXPECT_EQ(key.sip4, local.ip()->ipv4()->address());
  EXPECT_EQ(key.dip4, peer.ip()->ipv4()->address());
  EXPECT_EQ(key.family, 1);
  EXPECT_EQ(key.pad1, 0);
  EXPECT_EQ(key.pad2, 0);
  // Ports are network order in the low 16 bits, matching the eBPF program.
  EXPECT_EQ(key.sport, htons(1111));
  EXPECT_EQ(key.dport, htons(2222));
}

TEST(BuildSockKey, RejectsIpv6) {
  Address::Ipv6Instance v6("::1", 1111);
  Address::Ipv4Instance v4("1.2.3.4", 2222);

  SockKey key;
  EXPECT_FALSE(buildSockKey(v6, v4, key));
  EXPECT_FALSE(buildSockKey(v4, v6, key));
  EXPECT_FALSE(buildSockKey(v6, v6, key));
}

TEST(BuildSockKey, RejectsPipe) {
  auto pipe = *Address::PipeInstance::create("/tmp/sockmap_test.sock");
  Address::Ipv4Instance v4("1.2.3.4", 2222);

  SockKey key;
  EXPECT_FALSE(buildSockKey(*pipe, v4, key));
  EXPECT_FALSE(buildSockKey(v4, *pipe, key));
}

// The key crosses into the kernel, so both its layout and its byte values must match struct
// sock_key in `bpf/sockmap_kern.c`. The eBPF side cannot run in unprivileged CI, so the offsets
// guard against layout drift and the wire image guards against an encoding mismatch such as the
// htonl vs htons port byte order.
TEST(SockKey, LayoutMatchesKernelContract) {
  EXPECT_EQ(sizeof(SockKey), 20u);
  EXPECT_EQ(offsetof(SockKey, sip4), 0u);
  EXPECT_EQ(offsetof(SockKey, dip4), 4u);
  EXPECT_EQ(offsetof(SockKey, family), 8u);
  EXPECT_EQ(offsetof(SockKey, pad1), 9u);
  EXPECT_EQ(offsetof(SockKey, pad2), 10u);
  EXPECT_EQ(offsetof(SockKey, sport), 12u);
  EXPECT_EQ(offsetof(SockKey, dport), 16u);

  // A key built for 1.2.3.4:1111 -> 5.6.7.8:2222 must serialize to this exact wire image on the
  // little-endian targets Envoy supports.
  Address::Ipv4Instance local("1.2.3.4", 1111);
  Address::Ipv4Instance peer("5.6.7.8", 2222);
  SockKey key;
  ASSERT_TRUE(buildSockKey(local, peer, key));
  const uint8_t expected[sizeof(SockKey)] = {
      0x01, 0x02, 0x03, 0x04, // sip4 1.2.3.4 network order
      0x05, 0x06, 0x07, 0x08, // dip4 5.6.7.8 network order
      0x01, 0x00, 0x00, 0x00, // family 1, pads
      0x04, 0x57, 0x00, 0x00, // source port htons(1111) in the low 16 bits
      0x08, 0xae, 0x00, 0x00, // destination port htons(2222) in the low 16 bits
  };
  EXPECT_EQ(0, std::memcmp(&key, expected, sizeof(SockKey)));
}

// These literals restate the map definitions in `bpf/sockmap_kern.c`. Both must change together,
// or the loader refuses the object built from that file.
TEST(ExpectedMapLayout, RestatesKernelMapDefinitions) {
  EXPECT_EQ(BpfMapTypeArray, 2u);
  EXPECT_EQ(BpfMapTypeSockhash, 18u);
  EXPECT_EQ(SockhashLayout.type, BpfMapTypeSockhash);
  EXPECT_EQ(SockhashLayout.key_size, 20u);
  EXPECT_EQ(SockhashLayout.value_size, 4u);
  EXPECT_EQ(AccelPortsLayout.type, BpfMapTypeArray);
  EXPECT_EQ(AccelPortsLayout.key_size, 4u);
  EXPECT_EQ(AccelPortsLayout.value_size, 8u);
  EXPECT_EQ(AccelPortsLayout.max_entries, 1024u);
  EXPECT_EQ(AccelFilterLayout.type, BpfMapTypeArray);
  EXPECT_EQ(AccelFilterLayout.key_size, 4u);
  EXPECT_EQ(AccelFilterLayout.value_size, 4u);
  EXPECT_EQ(AccelFilterLayout.max_entries, 1u);
}

TEST(CheckMapLayout, AcceptsMatchingLayout) {
  EXPECT_TRUE(checkMapLayout("envoy_sockhash", SockhashLayout, {18, 20, 4, 65536}).ok());
  EXPECT_TRUE(checkMapLayout("envoy_accel_ports", AccelPortsLayout, {2, 4, 8, 1024}).ok());
  EXPECT_TRUE(checkMapLayout("envoy_accel_ports", AccelPortsLayout, {2, 4, 8, 2048}).ok());
  EXPECT_TRUE(checkMapLayout("envoy_accel_filter", AccelFilterLayout, {2, 4, 4, 1}).ok());
}

// Another key size makes every entry user space writes miss the lookups the programs make.
TEST(CheckMapLayout, RejectsKeySizeMismatch) {
  absl::Status status = checkMapLayout("envoy_sockhash", SockhashLayout, {18, 40, 4, 65536});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_sockhash has type 18, key size 40, value size 4 and "
                              "max_entries 65536, Envoy needs type 18, key size 20, value size 4 "
                              "and max_entries of at least 1");

  status = checkMapLayout("envoy_sockhash", SockhashLayout, {18, 16, 4, 65536});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_sockhash has type 18, key size 16, value size 4 and "
                              "max_entries 65536, Envoy needs type 18, key size 20, value size 4 "
                              "and max_entries of at least 1");
}

// Another value size makes the kernel read past or short of the value user space writes. A sockhash
// also accepts a 64-bit socket fd and an array accepts any value size.
TEST(CheckMapLayout, RejectsValueSizeMismatch) {
  absl::Status status = checkMapLayout("envoy_sockhash", SockhashLayout, {18, 20, 8, 65536});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_sockhash has type 18, key size 20, value size 8 and "
                              "max_entries 65536, Envoy needs type 18, key size 20, value size 4 "
                              "and max_entries of at least 1");

  status = checkMapLayout("envoy_accel_ports", AccelPortsLayout, {2, 4, 4, 1024});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
}

// The kernel copies the value once per possible CPU on an update of a per-CPU map, so a per-CPU
// array with matching sizes would read past the single value user space writes.
TEST(CheckMapLayout, RejectsTypeMismatch) {
  absl::Status status = checkMapLayout("envoy_accel_ports", AccelPortsLayout, {6, 4, 8, 1024});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_accel_ports has type 6, key size 4, value size 8 and "
                              "max_entries 1024, Envoy needs type 2, key size 4, value size 8 and "
                              "max_entries of at least 1024");

  status = checkMapLayout("envoy_sockhash", SockhashLayout, {15, 20, 4, 65536});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
}

// A bitmap map with fewer words than the bitmap rejects the writes for the high ports.
TEST(CheckMapLayout, RejectsTooFewEntries) {
  absl::Status status = checkMapLayout("envoy_accel_ports", AccelPortsLayout, {2, 4, 8, 512});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);

  status = checkMapLayout("envoy_accel_filter", AccelFilterLayout, {2, 4, 4, 0});
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
}

// Layouts libbpf reads from the object built from `bpf/sockmap_kern.c`, and two that differ.
constexpr BpfMapLayout ShippedSockhash{18, 20, 4, 65536};
constexpr BpfMapLayout ShippedPorts{2, 4, 8, 1024};
constexpr BpfMapLayout ShippedFilter{2, 4, 4, 1};
constexpr BpfMapLayout WideSockhash{18, 24, 4, 65536};
constexpr BpfMapLayout PerCpuPorts{6, 4, 8, 1024};

BpfDatapathConfig makeConfig(bool register_user_space_sockets, bool scoped) {
  BpfDatapathConfig config;
  config.register_user_space_sockets = register_user_space_sockets;
  if (scoped) {
    config.accelerated_ports = {{9211, 9212}};
  }
  return config;
}

TEST(CheckObjectLayout, AcceptsShippedObject) {
  for (const bool register_user_space_sockets : {true, false}) {
    for (const bool scoped : {true, false}) {
      EXPECT_TRUE(checkObjectLayout(makeConfig(register_user_space_sockets, scoped),
                                    ShippedSockhash, ShippedPorts, ShippedFilter)
                      .ok());
    }
  }
}

TEST(CheckObjectLayout, RefusesSockhashMismatchWithUserSpaceRegistration) {
  const absl::Status status =
      checkObjectLayout(makeConfig(true, false), WideSockhash, ShippedPorts, ShippedFilter);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_sockhash has type 18, key size 24, value size 4 and "
                              "max_entries 65536, Envoy needs type 18, key size 20, value size 4 "
                              "and max_entries of at least 1");
}

// Without user space registration only the programs read and write the sockhash.
TEST(CheckObjectLayout, IgnoresSockhashWithoutUserSpaceRegistration) {
  EXPECT_TRUE(
      checkObjectLayout(makeConfig(false, false), WideSockhash, ShippedPorts, ShippedFilter).ok());
  EXPECT_TRUE(
      checkObjectLayout(makeConfig(false, true), WideSockhash, ShippedPorts, ShippedFilter).ok());
}

// User space never writes the allowlist maps when `accelerated_ports` is empty.
TEST(CheckObjectLayout, IgnoresAllowlistMapsWithoutAcceleratedPorts) {
  EXPECT_TRUE(
      checkObjectLayout(makeConfig(true, false), ShippedSockhash, PerCpuPorts, ShippedFilter).ok());
  EXPECT_TRUE(
      checkObjectLayout(makeConfig(true, false), ShippedSockhash, std::nullopt, std::nullopt).ok());
}

TEST(CheckObjectLayout, RefusesAllowlistMismatchWithAcceleratedPorts) {
  const absl::Status status =
      checkObjectLayout(makeConfig(true, true), ShippedSockhash, PerCpuPorts, ShippedFilter);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_accel_ports has type 6, key size 4, value size 8 and "
                              "max_entries 1024, Envoy needs type 2, key size 4, value size 8 and "
                              "max_entries of at least 1024");
}

// An object without the allowlist maps cannot scope registration to the configured ports.
TEST(CheckObjectLayout, RefusesMissingAllowlistMapWithAcceleratedPorts) {
  absl::Status status =
      checkObjectLayout(makeConfig(true, true), ShippedSockhash, std::nullopt, ShippedFilter);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_accel_ports is missing");

  status = checkObjectLayout(makeConfig(true, true), ShippedSockhash, ShippedPorts, std::nullopt);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(), "eBPF map envoy_accel_filter is missing");
}

TEST(CheckObjectLayout, ReportsEveryMismatch) {
  const absl::Status status =
      checkObjectLayout(makeConfig(true, true), WideSockhash, PerCpuPorts, std::nullopt);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(status.message(),
            "eBPF map envoy_sockhash has type 18, key size 24, value size 4 and max_entries "
            "65536, Envoy needs type 18, key size 20, value size 4 and max_entries of at least 1; "
            "eBPF map envoy_accel_ports has type 6, key size 4, value size 8 and max_entries "
            "1024, Envoy needs type 2, key size 4, value size 8 and max_entries of at least 1024; "
            "eBPF map envoy_accel_filter is missing");
}

// Without `ENVOY_ENABLE_SOCKMAP` the datapath is a no-op, so every configuration falls back to the
// standard datapath by returning a null datapath, including when accelerated_ports is set.
TEST(CreateBpfDatapath, ReturnsNullWhenNotCompiledIn) {
  BpfDatapathConfig config;
  config.sockhash_max_entries = 1024;
  config.accelerated_ports = {{9211, 9212}, {6000, 6010}};

  EXPECT_EQ(createBpfDatapath(config), nullptr);

  config.bpf_program_path = "/does/not/exist.o";
  EXPECT_EQ(createBpfDatapath(config), nullptr);
}

} // namespace
} // namespace Network
} // namespace Envoy
