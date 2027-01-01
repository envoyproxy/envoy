// Runs route.bpf.c on a loopback reuseport group, as `SK_REUSEPORT` programs don't support
// `BPF_PROG_TEST_RUN`, see https://docs.ebpf.io/linux/syscall/BPF_PROG_TEST_RUN/.

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "envoy/common/platform.h"

#include "source/extensions/quic/connection_id_generator/listener_generation/bpf.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/routing_config.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/scoped_fd.h"

#include "test/test_common/environment.h"
#include "test/test_common/status_utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {
namespace {

constexpr uint32_t kWorkers = 4;
constexpr uint32_t kGenerations = 2;
constexpr uint32_t kSenders = 32;
constexpr uint8_t kShortHeader = 0x40;
constexpr uint32_t kQuicVersion1 = 0x00000001;
constexpr uint32_t kQuicVersion2 = 0x6b3343cf;
// The first byte of the long header packet types, RFC 9000 17.2 and RFC 9369 3.2.
constexpr uint8_t kInitial = 0xc0;
constexpr uint8_t kZeroRtt = 0xd0;
constexpr uint8_t kHandshake = 0xe0;
constexpr uint8_t kV2Handshake = 0xf0;
constexpr cid_key kKey = {{0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL}};

std::string longHeader(const std::string& dcid, uint8_t first_byte = kInitial,
                       uint32_t quic_version = kQuicVersion1) {
  std::string out(1, static_cast<char>(first_byte));
  const uint32_t version = htonl(quic_version);
  out.append(reinterpret_cast<const char*>(&version), sizeof(version));
  out.push_back(static_cast<char>(dcid.size()));
  out += dcid;
  out.push_back('\0'); // Empty source connection ID.
  out.resize(64, '\0');
  return out;
}

std::string shortHeader(const std::string& dcid) {
  std::string out(1, static_cast<char>(kShortHeader));
  out += dcid;
  out.resize(64, '\0');
  return out;
}

// Each generation has its own sockets, so that the generation of a routing decision shows in the
// receiving socket.
int generationSocket(uint32_t generation, uint32_t worker) {
  return static_cast<int>((generation - 1) * kWorkers + worker);
}

uint32_t generationOf(int socket) { return static_cast<uint32_t>(socket) / kWorkers + 1; }

enum class CidMasking { Masked, Unmasked };

class RouteBpfTest : public testing::TestWithParam<CidMasking> {
protected:
  bool masked() const { return GetParam() == CidMasking::Masked; }

  // A connection ID the server issued, see routing_config.h.
  std::string cid(uint8_t random_byte, uint8_t generation, uint8_t worker) const {
    std::string out(LISTENER_GENERATION_CID_LENGTH, static_cast<char>(random_byte));
    const uint64_t h =
        masked() ? listener_generation_cid_hash(&kKey, reinterpret_cast<const uint8_t*>(out.data()))
                 : 0;
    out[LISTENER_GENERATION_CID_GENERATION_OFFSET] = static_cast<char>(generation ^ (h >> 8));
    out[LISTENER_GENERATION_CID_WORKER_OFFSET] = static_cast<char>(worker ^ h);
    return out;
  }

  void SetUp() override {
    // Probes the privileges with the cheapest BPF object.
    const absl::StatusOr<ScopedFd> probe =
        bpf_.createReuseportSockArray(1, sizeof(uint64_t), "probe");
    if (absl::IsPermissionDenied(probe.status()) && std::getenv("ENVOY_BPF_REQUIRED") == nullptr) {
      GTEST_SKIP() << "loading BPF programs needs CAP_BPF: " << probe.status();
    }
    ASSERT_OK(probe.status());

    const std::string object =
        TestEnvironment::readFileToStringForTest(TestEnvironment::runfilesPath(
            "source/extensions/quic/connection_id_generator/listener_generation/route.bpf.o"));
    absl::StatusOr<Bpf::Object> loaded =
        bpf_.loadObject({reinterpret_cast<const uint8_t*>(object.data()), object.size()},
                        "listener_generation_select_socket", {"generations", "routing", "cid_key"});
    ASSERT_OK(loaded.status());
    program_ = std::move(loaded->program_);
    generations_ = std::move(loaded->maps_[0]);
    routing_ = std::move(loaded->maps_[1]);
    ASSERT_OK(bpf_.update(loaded->maps_[2].fd(), 0u, kKey));

    for (uint32_t i = 0; i < kGenerations * kWorkers; i++) {
      sockets_.push_back(bindSocket());
    }
    addGeneration(1);
    addGeneration(2);
    setRouting(/*generation=*/1, kWorkers);

    for (uint32_t i = 0; i < kSenders; i++) {
      senders_.push_back(ScopedFd(::socket(AF_INET, SOCK_DGRAM, 0)));
      ASSERT_TRUE(senders_.back().isValid());
      ASSERT_EQ(::connect(senders_.back().fd(), reinterpret_cast<const sockaddr*>(&address_),
                          sizeof(address_)),
                0);
    }
  }

  ScopedFd bindSocket() {
    ScopedFd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0));
    EXPECT_TRUE(fd.isValid());
    const int one = 1;
    EXPECT_EQ(::setsockopt(fd.fd(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)), 0);
    if (sockets_.empty()) {
      address_.sin_family = AF_INET;
      address_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      address_.sin_port = 0;
    }
    EXPECT_EQ(::bind(fd.fd(), reinterpret_cast<const sockaddr*>(&address_), sizeof(address_)), 0);
    if (sockets_.empty()) {
      socklen_t len = sizeof(address_);
      EXPECT_EQ(::getsockname(fd.fd(), reinterpret_cast<sockaddr*>(&address_), &len), 0);
    }
    const int program_fd = program_.fd();
    EXPECT_EQ(::setsockopt(fd.fd(), SOL_SOCKET, SO_ATTACH_REUSEPORT_EBPF, &program_fd,
                           sizeof(program_fd)),
              0);
    return fd;
  }

  void addGeneration(uint32_t generation) {
    absl::StatusOr<ScopedFd> workers =
        bpf_.createReuseportSockArray(LISTENER_GENERATION_MAX_WORKERS, sizeof(uint64_t), "workers");
    ASSERT_OK(workers.status());
    for (uint32_t worker = 0; worker < kWorkers; worker++) {
      ASSERT_OK(
          bpf_.update(workers->fd(), worker,
                      static_cast<uint64_t>(sockets_[generationSocket(generation, worker)].fd())));
    }
    ASSERT_OK(bpf_.update(generations_.fd(), generation, static_cast<uint32_t>(workers->fd())));
    worker_maps_.push_back(std::move(*workers));
  }

  void setRouting(uint8_t generation, uint32_t concurrency) {
    routing_config config{};
    config.generation = generation;
    config.published = concurrency != 0;
    config.last_worker_index = static_cast<uint8_t>(concurrency - 1);
    config.masked = masked();
    ASSERT_OK(bpf_.update(routing_.fd(), 0u, config));
  }

  // Sends a datagram from a sender and returns the index of the socket that received it, or -1.
  // Fails if a socket also holds a late datagram of an earlier send.
  int route(const std::string& datagram, uint32_t sender = 0) {
    EXPECT_EQ(::send(senders_[sender].fd(), datagram.data(), datagram.size(), 0),
              static_cast<ssize_t>(datagram.size()));
    std::vector<pollfd> fds;
    for (const ScopedFd& socket : sockets_) {
      fds.push_back({socket.fd(), POLLIN, 0});
    }
    if (::poll(fds.data(), fds.size(), /*timeout_ms=*/2000) <= 0) {
      return -1;
    }
    int received_by = -1;
    for (uint32_t i = 0; i < fds.size(); i++) {
      std::array<char, 128> buffer;
      while (::recv(fds[i].fd, buffer.data(), buffer.size(), 0) >= 0) {
        EXPECT_EQ(received_by, -1) << "a second datagram arrived";
        received_by = static_cast<int>(i);
      }
    }
    return received_by;
  }

  // Expects the packets of every sender to reach a single socket of the published generation, and
  // the senders to spread over its workers.
  void expectSpreadOverPublishedGeneration(const std::vector<std::string>& datagrams,
                                           uint32_t generation, uint32_t concurrency) {
    std::set<int> workers;
    for (uint32_t sender = 0; sender < kSenders; sender++) {
      const int socket = route(datagrams[0], sender);
      ASSERT_GE(socket, 0);
      EXPECT_EQ(generationOf(socket), generation);
      EXPECT_LT(static_cast<uint32_t>(socket) % kWorkers, concurrency);
      for (const std::string& datagram : datagrams) {
        EXPECT_EQ(route(datagram, sender), socket);
      }
      workers.insert(socket);
    }
    EXPECT_GT(workers.size(), 1u);
  }

  BpfImpl bpf_;
  ScopedFd program_;
  ScopedFd generations_;
  ScopedFd routing_;
  std::vector<ScopedFd> worker_maps_;
  std::vector<ScopedFd> sockets_;
  std::vector<ScopedFd> senders_;
  sockaddr_in address_{};
};

INSTANTIATE_TEST_SUITE_P(CidMasking, RouteBpfTest,
                         testing::Values(CidMasking::Masked, CidMasking::Unmasked),
                         [](const testing::TestParamInfo<CidMasking>& info) {
                           return info.param == CidMasking::Masked ? "Masked" : "Unmasked";
                         });

// Handshake packets only carry connection IDs the server issued, also of a generation that isn't
// published.
TEST_P(RouteBpfTest, HandshakeRoutesByConnectionId) {
  for (uint8_t worker = 0; worker < kWorkers; worker++) {
    for (const uint8_t random_byte : {0x00, 0x5a, 0xff}) {
      EXPECT_EQ(route(longHeader(cid(random_byte, 1, worker), kHandshake)),
                generationSocket(1, worker));
      EXPECT_EQ(route(longHeader(cid(random_byte, 2, worker), kHandshake)),
                generationSocket(2, worker));
      EXPECT_EQ(route(longHeader(cid(random_byte, 2, worker), kV2Handshake, kQuicVersion2)),
                generationSocket(2, worker));
    }
  }
}

// Initial and 0-RTT packets go by the 4-tuple hash even with a connection ID Envoy issued. So do
// packets whose type byte is Handshake only in the other QUIC version.
TEST_P(RouteBpfTest, OtherLongHeadersIgnoreConnectionId) {
  expectSpreadOverPublishedGeneration(
      {
          longHeader(cid(0x5a, 2, 3), kInitial),
          longHeader(cid(0x5a, 2, 3), kZeroRtt),
          longHeader(cid(0x5a, 2, 3), kHandshake, kQuicVersion2),
          longHeader(cid(0x5a, 2, 3), kV2Handshake, kQuicVersion1),
      },
      1, kWorkers);
}

// Also to a generation that isn't published.
TEST_P(RouteBpfTest, ShortHeaderRoutesByConnectionId) {
  for (uint8_t worker = 0; worker < kWorkers; worker++) {
    for (const uint8_t random_byte : {0x00, 0x5a, 0xff}) {
      EXPECT_EQ(route(shortHeader(cid(random_byte, 1, worker))), generationSocket(1, worker));
      EXPECT_EQ(route(shortHeader(cid(random_byte, 2, worker))), generationSocket(2, worker));
    }
  }
}

// The connection IDs of a first flight that a client chose, of any length a client may choose.
TEST_P(RouteBpfTest, ClientConnectionIdsSpreadOverPublishedGeneration) {
  const std::vector<std::string> first_flight = {
      longHeader(std::string(LISTENER_GENERATION_MIN_CLIENT_CID_LENGTH, '\x01')),
      longHeader(std::string(LISTENER_GENERATION_CID_LENGTH, '\x04')),
      longHeader(std::string(LISTENER_GENERATION_CID_LENGTH, '\x04'), kZeroRtt),
      longHeader(std::string(18, '\x02')),
      longHeader(std::string(20, '\x03'), kInitial, kQuicVersion2),
  };
  expectSpreadOverPublishedGeneration(first_flight, 1, kWorkers);
  setRouting(/*generation=*/2, kWorkers);
  expectSpreadOverPublishedGeneration(first_flight, 2, kWorkers);
}

TEST_P(RouteBpfTest, FallbackUsesPublishedConcurrency) {
  setRouting(/*generation=*/1, /*concurrency=*/2);
  expectSpreadOverPublishedGeneration({longHeader(cid(0x5a, 1, 3))}, 1, 2);
}

// The instance that issued the connection ID exited: the published generation handles the packet.
TEST_P(RouteBpfTest, IssuedConnectionIdWithoutSocketFallsBack) {
  expectSpreadOverPublishedGeneration(
      {longHeader(cid(0x5a, 1, kWorkers + 3), kHandshake), longHeader(cid(0x5a, 7, 0), kHandshake)},
      1, kWorkers);
  // Short headers are left to the kernel, any instance resets the connection.
  EXPECT_GE(route(shortHeader(cid(0x5a, 7, 0))), 0);
}

// Sent with UDP_SEGMENT, the payload is past data_end.
TEST_P(RouteBpfTest, RoutesPayloadOutsideLinearData) {
  const int segment_size = 1200;
  ASSERT_EQ(
      ::setsockopt(senders_[0].fd(), IPPROTO_UDP, UDP_SEGMENT, &segment_size, sizeof(segment_size)),
      0);
  EXPECT_EQ(route(shortHeader(cid(0x5a, 2, 1))), generationSocket(2, 1));
  EXPECT_EQ(route(longHeader(cid(0x5a, 2, 3), kHandshake)), generationSocket(2, 3));
}

// The cases the program leaves to the kernel's hash selection: the datagram must still be
// delivered.
TEST_P(RouteBpfTest, LeavesUnroutablePacketsToKernel) {
  // Shorter than the connection ID of a client's first Initial.
  EXPECT_GE(route(longHeader(std::string(4, '\x01'))), 0);
  // Too short to be QUIC packets.
  EXPECT_GE(route(shortHeader(cid(0, 1, 0)).substr(0, 15)), 0);
  EXPECT_GE(route(longHeader(cid(0, 1, 0), kHandshake).substr(0, 15)), 0);
  EXPECT_GE(route(std::string("\xc0\x00", 2)), 0);
}

TEST_P(RouteBpfTest, NoPublishedGenerationLeavesNewConnectionsToKernel) {
  setRouting(/*generation=*/0, /*concurrency=*/0);
  EXPECT_GE(route(longHeader(cid(0x5a, 1, 0))), 0);
  // Established connections are still routed.
  EXPECT_EQ(route(shortHeader(cid(0, 2, 1))), generationSocket(2, 1));
}

} // namespace
} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
