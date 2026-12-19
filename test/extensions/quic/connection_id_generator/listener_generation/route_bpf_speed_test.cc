// Time in the kernel's reuseport_select_sock() per datagram, from `fentry` to `fexit`, by the
// program attached to the reuseport group. bpf_ns is the eBPF program's run time from the kernel's
// stats, it needs kernel.bpf_stats_enabled=1.

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <iterator>
#include <string>
#include <vector>

#include "envoy/common/exception.h"

#include "source/common/common/assert.h"
#include "source/common/common/utility.h"
#include "source/common/quic/envoy_deterministic_connection_id_generator.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/bpf.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/listener_generation.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/route_bpf_embedded.h"

#include "test/extensions/quic/connection_id_generator/listener_generation/select_timing_bpf_embedded.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/network_utility.h"

#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {
namespace {

constexpr uint32_t kWorkers = 4;
constexpr uint8_t kGeneration = 1;
constexpr cid_key kKey = {{0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL}};

enum class Selection {
  // The kernel's 4-tuple hash.
  NoProgram,
  // The deterministic connection id generator's classic BPF program.
  Deterministic,
  ListenerGeneration,
  // An SK_REUSEPORT_reuseport program that only returns SK_PASS, the cost of running any program.
  EmptyProgram,
};

enum class Packet { ShortHeader, Initial };

// A datagram with a connection id the server issued.
std::string makeDatagram(Packet packet, bool masked) {
  ListenerGenerationConnectionIdGenerator generator(
      *quic::QuicRandom::GetInstance(), masked ? std::make_optional(kKey) : std::nullopt,
      kGeneration, /*worker_index=*/1);
  const quic::QuicConnectionId cid = *generator.GenerateNextConnectionId({});
  const absl::string_view id(cid.data(), cid.length());
  std::string out =
      packet == Packet::ShortHeader
          ? absl::StrCat("\x40", id)
          // QUIC version 1, the connection id and an empty source connection id.
          : absl::StrCat(absl::string_view("\xc0\0\0\0\x01", 5), std::string(1, cid.length()), id,
                         absl::string_view("\0", 1));
  out.resize(1200, '\0');
  return out;
}

class ReuseportGroup {
public:
  absl::Status initialize(Selection selection, bool masked) {
    if (selection == Selection::ListenerGeneration) {
      RETURN_IF_NOT_OK(loadProgram());
    } else if (selection == Selection::EmptyProgram) {
      RETURN_IF_NOT_OK(loadEmptyProgram());
    }
    if (selection == Selection::Deterministic) {
      absl::StatusOr<Network::Socket::OptionConstSharedPtr> option =
          deterministic_.createCompatibleLinuxBpfSocketOption(kWorkers);
      RETURN_IF_NOT_OK_REF(option.status());
      testing::StrictMock<Network::MockListenSocket> socket;
      attach_option_ = SO_ATTACH_REUSEPORT_CBPF;
      attach_value_ =
          (*option)
              ->getOptionDetails(socket, envoy::config::core::v3::SocketOption::STATE_BOUND)
              ->value_;
    } else if (program_.isValid()) {
      const int fd = program_.fd();
      attach_option_ = SO_ATTACH_REUSEPORT_EBPF;
      attach_value_.assign(reinterpret_cast<const char*>(&fd), sizeof(fd));
    }
    address_.sin_port = htons(Network::Test::bindFreeLoopbackPort(Network::Address::IpVersion::v4,
                                                                  Network::Socket::Type::Datagram)
                                  .first->ip()
                                  ->port());
    for (uint32_t worker = 0; worker < kWorkers; worker++) {
      RETURN_IF_NOT_OK(addSocket());
    }
    if (selection == Selection::ListenerGeneration) {
      RETURN_IF_NOT_OK(publishGeneration(masked));
    }
    sender_ = ScopedFd(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!sender_.isValid()) {
      return absl::ErrnoToStatus(errno, "socket");
    }
    if (::connect(sender_.fd(), reinterpret_cast<const sockaddr*>(&address_), sizeof(address_)) !=
        0) {
      return absl::ErrnoToStatus(errno, "connect");
    }
    return absl::OkStatus();
  }

  // Receivers aren't read, the socket is selected before a full receive buffer drops a datagram.
  void send(const std::string& datagram) {
    RELEASE_ASSERT(::send(sender_.fd(), datagram.data(), datagram.size(), 0) ==
                       static_cast<ssize_t>(datagram.size()),
                   errorDetails(errno));
  }

  // The run time and count of the routing program, zero without kernel.bpf_stats_enabled.
  std::pair<uint64_t, uint64_t> programStats() const {
    bpf_prog_info info{};
    uint32_t length = sizeof(info);
    if (!program_.isValid() || bpf_prog_get_info_by_fd(program_.fd(), &info, &length) != 0) {
      return {0, 0};
    }
    return {info.run_time_ns, info.run_cnt};
  }

private:
  absl::Status loadEmptyProgram() {
    const bpf_insn instructions[] = {
        {.code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = SK_PASS},
        {.code = BPF_JMP | BPF_EXIT},
    };
    const int fd = bpf_prog_load(BPF_PROG_TYPE_SK_REUSEPORT, "empty", "Apache-2", instructions,
                                 std::size(instructions), nullptr);
    if (fd < 0) {
      return absl::ErrnoToStatus(-fd, "bpf_prog_load");
    }
    program_ = ScopedFd(fd);
    return absl::OkStatus();
  }

  absl::Status loadProgram() {
    // Embedded, as the benchmark main doesn't set up runfiles.
    absl::StatusOr<Bpf::Object> loaded =
        bpf_.loadObject({route_bpf_data, route_bpf_data_len}, "listener_generation_select_socket",
                        {"generations", "routing", "cid_key"});
    RETURN_IF_NOT_OK_REF(loaded.status());
    program_ = std::move(loaded->program_);
    generations_ = std::move(loaded->maps_[0]);
    routing_ = std::move(loaded->maps_[1]);
    return bpf_.update(loaded->maps_[2].fd(), 0u, kKey);
  }

  absl::Status addSocket() {
    ScopedFd fd(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!fd.isValid()) {
      return absl::ErrnoToStatus(errno, "socket");
    }
    const int one = 1;
    if (::setsockopt(fd.fd(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0) {
      return absl::ErrnoToStatus(errno, "SO_REUSEPORT");
    }
    if (::bind(fd.fd(), reinterpret_cast<const sockaddr*>(&address_), sizeof(address_)) != 0) {
      return absl::ErrnoToStatus(errno, "bind");
    }
    if (attach_option_ != 0 && ::setsockopt(fd.fd(), SOL_SOCKET, attach_option_,
                                            attach_value_.data(), attach_value_.size()) != 0) {
      return absl::ErrnoToStatus(errno, "attaching the selection program");
    }
    sockets_.push_back(std::move(fd));
    return absl::OkStatus();
  }

  absl::Status publishGeneration(bool masked) {
    absl::StatusOr<ScopedFd> workers =
        bpf_.createReuseportSockArray(LISTENER_GENERATION_MAX_WORKERS, sizeof(uint64_t), "workers");
    RETURN_IF_NOT_OK_REF(workers.status());
    for (uint32_t worker = 0; worker < kWorkers; worker++) {
      RETURN_IF_NOT_OK(
          bpf_.update(workers->fd(), worker, static_cast<uint64_t>(sockets_[worker].fd())));
    }
    RETURN_IF_NOT_OK(bpf_.update(generations_.fd(), uint32_t{kGeneration},
                                 static_cast<uint32_t>(workers->fd())));
    workers_ = std::move(*workers);
    routing_config config{};
    config.generation = kGeneration;
    config.version = LISTENER_GENERATION_VERSION;
    config.published = 1;
    config.last_worker_index = kWorkers - 1;
    config.masked = masked;
    return bpf_.update(routing_.fd(), 0u, config);
  }

  BpfImpl bpf_;
  // Owns the classic BPF program the attach option points to.
  EnvoyDeterministicConnectionIdGeneratorFactory deterministic_;
  ScopedFd program_;
  ScopedFd generations_;
  ScopedFd routing_;
  ScopedFd workers_;
  int attach_option_{0};
  std::string attach_value_;
  std::vector<ScopedFd> sockets_;
  ScopedFd sender_;
  sockaddr_in address_{.sin_family = AF_INET, .sin_port = 0, .sin_addr = {htonl(INADDR_LOOPBACK)}};
};

// Times reuseport_select_sock() in this process, see select_timing.bpf.c.
class SelectTimer {
public:
  ~SelectTimer() {
    for (bpf_link* link : links_) {
      bpf_link__destroy(link);
    }
    bpf_object__close(object_);
  }

  absl::Status attach() {
    object_ = bpf_object__open_mem(select_timing_bpf_data, select_timing_bpf_data_len, nullptr);
    if (object_ == nullptr) {
      return absl::ErrnoToStatus(errno, "bpf_object__open_mem");
    }
    const uint32_t tgid = ::getpid();
    if (bpf_map__set_initial_value(bpf_object__find_map_by_name(object_, ".rodata"), &tgid,
                                   sizeof(tgid)) != 0) {
      return absl::ErrnoToStatus(errno, "bpf_map__set_initial_value");
    }
    if (bpf_object__load(object_) != 0) {
      return absl::ErrnoToStatus(errno, "bpf_object__load");
    }
    bpf_program* program;
    bpf_object__for_each_program(program, object_) {
      bpf_link* link = bpf_program__attach(program);
      if (link == nullptr) {
        return absl::ErrnoToStatus(errno, "bpf_program__attach");
      }
      links_.push_back(link);
    }
    return absl::OkStatus();
  }

  std::pair<uint64_t, uint64_t> stats() const {
    // Matches struct timing.
    struct Timing {
      uint64_t start;
      uint64_t total_ns;
      uint64_t count;
    };
    const int cpus = libbpf_num_possible_cpus();
    RELEASE_ASSERT(cpus > 0, errorDetails(-cpus));
    std::vector<Timing> per_cpu(cpus);
    const uint32_t zero = 0;
    RELEASE_ASSERT(bpf_map_lookup_elem(bpf_object__find_map_fd_by_name(object_, "timings"), &zero,
                                       per_cpu.data()) == 0,
                   errorDetails(errno));
    uint64_t total_ns = 0;
    uint64_t count = 0;
    for (const Timing& timing : per_cpu) {
      total_ns += timing.total_ns;
      count += timing.count;
    }
    return {total_ns, count};
  }

private:
  bpf_object* object_{nullptr};
  std::vector<bpf_link*> links_;
};

void reuseportSelectSock(benchmark::State& state, Selection selection, Packet packet, bool masked) {
  const std::string datagram = makeDatagram(packet, masked);
  ReuseportGroup group;
  SelectTimer timer;
  absl::Status status = group.initialize(selection, masked);
  if (status.ok()) {
    status = timer.attach();
  }
  if (!status.ok()) {
    // Loading bpf programs needs `CAP_BPF`, tracing also `CAP_PERFMON`.
    RELEASE_ASSERT(absl::IsPermissionDenied(status), status.ToString());
    state.SkipWithError(status.ToString().c_str());
    return;
  }

  for ([[maybe_unused]] auto _ : state) {
    group.send(datagram);
  }

  const auto [select_time, selections] = timer.stats();
  const uint64_t sent = state.iterations();
  // Otherwise selections ran outside this process, or others' ran in it.
  RELEASE_ASSERT(selections == sent, fmt::format("timed {} selections of {}", selections, sent));
  // Manual time accumulates, so the reported time per iteration is the time per selection.
  state.SetIterationTime(static_cast<double>(select_time) / 1e9);
  if (const auto [time, runs] = group.programStats(); runs > 0) {
    state.counters["bpf_ns"] = static_cast<double>(time) / static_cast<double>(runs);
  }
}

BENCHMARK_CAPTURE(reuseportSelectSock, no_program_short_header, Selection::NoProgram,
                  Packet::ShortHeader, true)
    ->UseManualTime();
BENCHMARK_CAPTURE(reuseportSelectSock, no_program_initial, Selection::NoProgram, Packet::Initial,
                  true)
    ->UseManualTime();
BENCHMARK_CAPTURE(reuseportSelectSock, empty_ebpf_program_short_header, Selection::EmptyProgram,
                  Packet::ShortHeader, true)
    ->UseManualTime();
BENCHMARK_CAPTURE(reuseportSelectSock, deterministic_cbpf_short_header, Selection::Deterministic,
                  Packet::ShortHeader, true)
    ->UseManualTime();
BENCHMARK_CAPTURE(reuseportSelectSock, deterministic_cbpf_initial, Selection::Deterministic,
                  Packet::Initial, true)
    ->UseManualTime();
// Initials aren't routed by connection id
BENCHMARK_CAPTURE(reuseportSelectSock, listener_generation_ebpf_initial,
                  Selection::ListenerGeneration, Packet::Initial, true)
    ->UseManualTime();
BENCHMARK_CAPTURE(reuseportSelectSock, listener_generation_unmasked_ebpf_short_header,
                  Selection::ListenerGeneration, Packet::ShortHeader, false)
    ->UseManualTime();
BENCHMARK_CAPTURE(reuseportSelectSock, listener_generation_ebpf_short_header,
                  Selection::ListenerGeneration, Packet::ShortHeader, true)
    ->UseManualTime();

} // namespace
} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
