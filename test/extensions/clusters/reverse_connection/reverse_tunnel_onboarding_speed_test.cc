// What one idle reverse tunnel costs at each end, parked with RPING or onboarded as an idle HTTP/2
// connection checked by PING from both ends, on one worker dispatcher under simulated time, and
// what a burst of onboarding calls costs the worker.
//
// Each tunnel is a connected socket pair, two tunnels per node. Parked, the responder end is the
// real socket manager with a 10 s RPING interval and the initiator end a connection that echoes
// RPING, as the initiator's IO handle does. Onboarded, the responder end is a tunnel parked in the
// real socket manager, taken through its onboarding slot, kept tracked there, and run under an
// HTTP/2 client codec with a 4 s keepalive interval, 10 percent jitter and a 12 s timeout; the
// initiator end is an HTTP/2 server codec with a 10 s interval and a 15 s timeout. Memory is the
// allocator's growth per tunnel at each end. Wakeups are the reads each end handles plus the timer
// fires the other end observes as RPING or PING, per tunnel per simulated second. CPU is the
// process's user and system time per tunnel per simulated second, both ends together.
//
// Omitted from the onboarded responder end: the connection pool's client and codec client
// objects, the cluster's host and its host map entry, and the router. Omitted from the initiator
// end: the HTTP connection manager above the codec and the reverse connection IO handle.
//
// Note: this should be run with --compilation_mode=opt, and needs a file descriptor limit above
// twice the tunnel count.

#include <sys/resource.h>
#include <sys/socket.h>

#include <algorithm>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/v3/upstream_reverse_connection_socket_interface.pb.h"

#include "source/common/event/libevent.h"
#include "source/common/event/real_time_system.h"
#include "source/common/http/http2/codec_impl.h"
#include "source/common/http/utility.h"
#include "source/common/memory/stats.h"
#include "source/common/network/connection_socket_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/utility.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/reverse_tunnel_acceptor_extension.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/tunnel_onboarding_config.h"
#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/upstream_socket_manager.h"

#include "test/benchmark/main.h"
#include "test/common/http/http2/http2_frame.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/load_balancer.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "benchmark/benchmark.h"

using ::benchmark::State;
using Envoy::benchmark::skipExpensiveBenchmarks;
using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace ReverseConnection {
namespace {

namespace BootstrapReverseConnection = Envoy::Extensions::Bootstrap::ReverseConnection;
using Http2Frame = Http::Http2::Http2Frame;

constexpr std::chrono::seconds kRpingInterval{10};
constexpr std::chrono::seconds kMeasured{120};
constexpr uint32_t kTunnelsPerNode = 2;

double cpuSeconds() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  const auto seconds = [](const timeval& time) { return time.tv_sec + time.tv_usec / 1e6; };
  return seconds(usage.ru_utime) + seconds(usage.ru_stime);
}

// What one end of the tunnels observed.
struct EndCounts {
  uint64_t reads{0};
  // PING frames that are not acks, or RPING messages, each a timer fire of the other end.
  uint64_t peer_timer_fires{0};
};

// Counts the reads a connection handles and the other end's keepalives in them, and hands each
// read to the codec it drives or echoes it.
class TunnelEndFilter : public Network::ReadFilter {
public:
  explicit TunnelEndFilter(EndCounts& counts) : counts_(counts) {}

  Network::FilterStatus onData(Buffer::Instance& data, bool) override {
    ++counts_.reads;
    if (codec_ == nullptr) {
      counts_.peer_timer_fires += data.length() / 5;
      // An RPING echo, as the initiator's IO handle writes it.
      callbacks_->connection().write(data, false);
      return Network::FilterStatus::StopIteration;
    }
    countPings(data);
    RELEASE_ASSERT(codec_->dispatch(data).ok(), "");
    return Network::FilterStatus::StopIteration;
  }
  Network::FilterStatus onNewConnection() override { return Network::FilterStatus::Continue; }
  void initializeReadFilterCallbacks(Network::ReadFilterCallbacks& callbacks) override {
    callbacks_ = &callbacks;
  }

  void setCodec(Http::Connection* codec, bool skip_preface) {
    codec_ = codec;
    skip_ = skip_preface ? sizeof(Http2Frame::Preamble) - 1 : 0;
  }

private:
  // Walks the frame headers in the bytes read, across reads.
  void countPings(const Buffer::Instance& data) {
    pending_.append(data.toString());
    size_t offset = std::min(skip_, pending_.size());
    skip_ -= offset;
    while (pending_.size() - offset >= Http2Frame::HeaderSize) {
      const auto* header = reinterpret_cast<const uint8_t*>(pending_.data() + offset);
      const size_t length = (header[0] << 16) | (header[1] << 8) | header[2];
      if (pending_.size() - offset < Http2Frame::HeaderSize + length) {
        break;
      }
      if (header[3] == static_cast<uint8_t>(Http2Frame::Type::Ping) && (header[4] & 1) == 0) {
        ++counts_.peer_timer_fires;
      }
      offset += Http2Frame::HeaderSize + length;
    }
    pending_.erase(0, offset);
  }

  EndCounts& counts_;
  Http::Connection* codec_{};
  size_t skip_{0};
  std::string pending_;
  Network::ReadFilterCallbacks* callbacks_{};
};

// One tunnel end that runs over a connection on the worker dispatcher.
struct ConnectionEnd {
  Network::ServerConnectionPtr connection_;
  std::unique_ptr<Http::Connection> codec_;
};

class TunnelCostTest;

// Stands in for the reverse connection cluster: the pool's connect takes the slotted tunnel and
// runs an HTTP/2 client codec over it.
class BenchOnboarding : public Upstream::MockLoadBalancer,
                        public BootstrapReverseConnection::TunnelOnboarding {
public:
  explicit BenchOnboarding(TunnelCostTest& test) : test_(test) {}
  BootstrapReverseConnection::TunnelOnboardingResult
  onboardTunnel(const std::string& node_id) override;

private:
  TunnelCostTest& test_;
};

class TunnelCostTest {
public:
  TunnelCostTest()
      : raised_fd_limit_(raiseFdLimit()), api_(Api::createApiForTest(stats_store_, time_system_)),
        dispatcher_(api_->allocateDispatcher("worker_0")),
        stream_info_(time_system_, nullptr, StreamInfo::FilterState::LifeSpan::Connection),
        onboarding_(*this) {
    ON_CALL(server_context_, threadLocal()).WillByDefault(ReturnRef(thread_local_));
    ON_CALL(server_context_, scope()).WillByDefault(ReturnRef(*stats_store_.rootScope()));
    ON_CALL(server_context_.cluster_manager_, getThreadLocalCluster(_))
        .WillByDefault(Return(&cluster_));
    ON_CALL(cluster_, loadBalancer()).WillByDefault(ReturnRef(onboarding_));
    socket_interface_ =
        std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptor>(server_context_);
    extension_ = std::make_unique<BootstrapReverseConnection::ReverseTunnelAcceptorExtension>(
        *socket_interface_, server_context_, socket_interface_config_);
    socket_manager_ = std::make_unique<BootstrapReverseConnection::UpstreamSocketManager>(
        *dispatcher_, extension_.get());

    responder_options_ = keepaliveOptions(4, 10, 12);
    initiator_options_ = keepaliveOptions(10, 15, 15);
  }

  ~TunnelCostTest() {
    for (auto& end : ends_) {
      end.codec_.reset();
      end.connection_->close(Network::ConnectionCloseType::NoFlush);
    }
    ends_.clear();
    socket_manager_.reset();
    dispatcher_->clearDeferredDeleteList();
  }

  // Parks n tunnels with RPING. Returns the bytes allocated per tunnel at the responder end and
  // at the initiator end.
  std::pair<double, double> parkTunnels(uint32_t n) {
    const auto pairs = socketPairs(n);
    const uint64_t start = Memory::Stats::totalCurrentlyAllocated();
    for (uint32_t i = 0; i < n; ++i) {
      park(i, pairs[i].first, nullptr);
    }
    const uint64_t responder = Memory::Stats::totalCurrentlyAllocated();
    for (uint32_t i = 0; i < n; ++i) {
      ends_.push_back(connectionEnd(pairs[i].second, initiator_));
    }
    const uint64_t initiator = Memory::Stats::totalCurrentlyAllocated();
    return {static_cast<double>(responder - start) / n,
            static_cast<double>(initiator - responder) / n};
  }

  // Parks n tunnels and onboards each through the socket manager's slot. Returns the bytes
  // allocated per tunnel at the responder end and at the initiator end as built, and sets
  // settle_bytes_ to each end's growth per tunnel while the first frames and settings are
  // exchanged.
  std::pair<double, double> onboardTunnels(uint32_t n) {
    const auto pairs = socketPairs(n);
    const uint64_t start = Memory::Stats::totalCurrentlyAllocated();
    for (uint32_t i = 0; i < n; ++i) {
      park(i, pairs[i].first, onboardingConfig(std::chrono::milliseconds(1000)));
      RELEASE_ASSERT(socket_manager_->onboardSocket(pairs[i].first, onboarding_) ==
                         BootstrapReverseConnection::TunnelOnboardingResult::Onboarded,
                     "");
    }
    const uint64_t responder = Memory::Stats::totalCurrentlyAllocated();
    for (uint32_t i = 0; i < n; ++i) {
      auto end = connectionEnd(pairs[i].second, initiator_);
      end.codec_ = std::make_unique<Http::Http2::ServerConnectionImpl>(
          *end.connection_, server_callbacks_, codecStats(), random_, initiator_options_,
          Http::DEFAULT_MAX_REQUEST_HEADERS_KB, Http::DEFAULT_MAX_HEADERS_COUNT,
          envoy::config::core::v3::HttpProtocolOptions::ALLOW, overload_manager_);
      filters_.back()->setCodec(end.codec_.get(), /*skip_preface=*/true);
      ends_.push_back(std::move(end));
    }
    const uint64_t initiator = Memory::Stats::totalCurrentlyAllocated();
    settle_bytes_ = settleEndsApart(n);
    return {static_cast<double>(responder - start) / n,
            static_cast<double>(initiator - responder) / n};
  }

  std::pair<double, double> settleBytes() const { return settle_bytes_; }

  // Parks n tunnels whose listener onboards with a 1 s RPING interval, so every first RPING and
  // its answered echo fall in one 150 ms jitter window, and runs the worker through it. Returns
  // the longest single dispatcher pass and the dispatcher's time across the burst window per
  // tunnel, in microseconds.
  std::pair<double, double> onboardBurst(uint32_t n) {
    const auto pairs = socketPairs(n);
    const auto config = onboardingConfig(std::chrono::milliseconds(1000));
    for (uint32_t i = 0; i < n; ++i) {
      park(i, pairs[i].first, config);
      ends_.push_back(connectionEnd(pairs[i].second, initiator_));
    }
    advance(std::chrono::milliseconds(950));
    double longest_us = 0;
    double total_us = 0;
    for (int step = 0; step < 40; ++step) {
      const MonotonicTime begin = real_time_.monotonicTime();
      time_system_.advanceTimeAndRun(std::chrono::milliseconds(5), *dispatcher_,
                                     Event::Dispatcher::RunType::NonBlock);
      const double us =
          std::chrono::duration<double, std::micro>(real_time_.monotonicTime() - begin).count();
      longest_us = std::max(longest_us, us);
      total_us += us;
    }
    const uint64_t onboarded = counter("onboarded");
    RELEASE_ASSERT(onboarded == n, absl::StrCat("onboarded ", onboarded, " of ", n));
    return {longest_us, total_us / n};
  }

  // Runs the worker over the measured window and returns the CPU seconds it took.
  double runIdle() {
    responder_ = {};
    initiator_ = {};
    const double start = cpuSeconds();
    advance(kMeasured);
    const double cpu = cpuSeconds() - start;
    // Every tunnel stayed up with no missed check.
    for (const auto& end : ends_) {
      RELEASE_ASSERT(end.connection_->state() == Network::Connection::State::Open, "");
    }
    RELEASE_ASSERT(codecStats().keepalive_timeout_.value() == 0, "");
    for (absl::string_view reason : {"idle_ping_timeout", "idle_peer_close", "idle_read_error",
                                     "idle_ping_write_failure", "idle_unexpected_data"}) {
      const auto stat = TestUtility::findCounter(
          stats_store_, absl::StrCat("reverse_tunnel_acceptor.idle_close.", reason));
      RELEASE_ASSERT(stat == nullptr || stat->value() == 0, std::string(reason));
    }
    return cpu;
  }

  const EndCounts& responder() const { return responder_; }
  const EndCounts& initiator() const { return initiator_; }

  // The pool's connect: takes the slotted tunnel and runs an HTTP/2 client codec over it.
  bool connectSlotted(const std::string& node_id) {
    Network::ConnectionSocketPtr socket = socket_manager_->takeOnboardingSocket(node_id);
    if (socket == nullptr) {
      return false;
    }
    ConnectionEnd end;
    end.connection_ = dispatcher_->createServerConnection(
        std::move(socket), std::make_unique<Network::RawBufferSocket>(), stream_info_);
    filters_.push_back(std::make_shared<TunnelEndFilter>(responder_));
    end.connection_->addReadFilter(filters_.back());
    RELEASE_ASSERT(end.connection_->initializeReadFilters(), "");
    end.codec_ = std::make_unique<Http::Http2::ClientConnectionImpl>(
        *end.connection_, client_callbacks_, codecStats(), random_, responder_options_,
        Http::DEFAULT_MAX_REQUEST_HEADERS_KB, Http::DEFAULT_MAX_HEADERS_COUNT,
        Http::Http2::ProdNghttp2SessionFactory::get());
    filters_.back()->setCodec(end.codec_.get(), /*skip_preface=*/false);
    client_ends_.push_back(ends_.size());
    ends_.push_back(std::move(end));
    return true;
  }

private:
  static bool raiseFdLimit() {
    Event::Libevent::Global::initialize();
    rlimit limit{};
    getrlimit(RLIMIT_NOFILE, &limit);
    limit.rlim_cur = limit.rlim_max;
    return setrlimit(RLIMIT_NOFILE, &limit) == 0;
  }

  static envoy::config::core::v3::Http2ProtocolOptions
  keepaliveOptions(int64_t interval_seconds, double jitter_percent, int64_t timeout_seconds) {
    envoy::config::core::v3::Http2ProtocolOptions options;
    auto* keepalive = options.mutable_connection_keepalive();
    keepalive->mutable_interval()->set_seconds(interval_seconds);
    keepalive->mutable_interval_jitter()->set_value(jitter_percent);
    keepalive->mutable_timeout()->set_seconds(timeout_seconds);
    auto validated = ::Envoy::Http2::Utility::initializeAndValidateOptions(options);
    RELEASE_ASSERT(validated.ok(), "");
    return validated.value();
  }

  static BootstrapReverseConnection::TunnelOnboardingConfigConstSharedPtr
  onboardingConfig(std::chrono::milliseconds ping_interval) {
    return std::make_shared<const BootstrapReverseConnection::TunnelOnboardingConfig>(
        "responder", 0, ping_interval, std::chrono::milliseconds(17000), false, nullptr);
  }

  void park(uint32_t i, os_fd_t fd,
            BootstrapReverseConnection::TunnelOnboardingConfigConstSharedPtr config) {
    socket_manager_->addConnectionSocket(absl::StrCat("node-", i / kTunnelsPerNode), "cluster",
                                         socketOn(fd), kRpingInterval, true /* rebalanced */, {},
                                         {}, {}, false, std::move(config));
  }

  // The client's first frames go out at its first keepalive, so send them now. Each pass then runs
  // one end's reads and writes with the other end's reads disabled, so the growth of a pass belongs
  // to that end alone, until the settings exchange is done. Returns the growth per tunnel of the
  // responder end and of the initiator end.
  std::pair<double, double> settleEndsApart(uint32_t n) {
    std::vector<bool> responder_end(ends_.size(), false);
    for (const size_t index : client_ends_) {
      responder_end[index] = true;
    }
    auto read_disable = [&](bool responder, bool disable) {
      for (size_t i = 0; i < ends_.size(); ++i) {
        if (responder_end[i] == responder) {
          ends_[i].connection_->readDisable(disable);
        }
      }
    };
    int64_t growth[2] = {0, 0};
    read_disable(false, true);
    uint64_t before = Memory::Stats::totalCurrentlyAllocated();
    for (const size_t index : client_ends_) {
      Buffer::OwnedImpl empty;
      RELEASE_ASSERT(ends_[index].codec_->dispatch(empty).ok(), "");
    }
    // The responder's preface and settings, the initiator's settings and ack, the responder's ack,
    // and the initiator's read of it.
    for (int pass = 0; pass < 4; ++pass) {
      const bool responder = pass % 2 == 0;
      if (pass > 0) {
        read_disable(!responder, true);
        read_disable(responder, false);
      }
      advance(std::chrono::milliseconds(50));
      const uint64_t after = Memory::Stats::totalCurrentlyAllocated();
      growth[responder ? 0 : 1] += static_cast<int64_t>(after) - static_cast<int64_t>(before);
      before = after;
    }
    read_disable(true, false);
    return {static_cast<double>(growth[0]) / n, static_cast<double>(growth[1]) / n};
  }

  uint64_t counter(absl::string_view name) {
    const auto stat =
        TestUtility::findCounter(stats_store_, absl::StrCat("reverse_tunnel_acceptor.", name));
    return stat == nullptr ? 0 : stat->value();
  }

  Http::Http2::CodecStats& codecStats() {
    return Http::Http2::CodecStats::atomicGet(codec_stats_, *stats_store_.rootScope());
  }

  static std::vector<std::pair<os_fd_t, os_fd_t>> socketPairs(uint32_t n) {
    std::vector<std::pair<os_fd_t, os_fd_t>> pairs(n);
    for (auto& pair : pairs) {
      int fds[2];
      RELEASE_ASSERT(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) == 0,
                     "socketpair failed; raise the file descriptor limit");
      pair = {fds[0], fds[1]};
    }
    return pairs;
  }

  static Network::ConnectionSocketPtr socketOn(os_fd_t fd) {
    static const auto address = Network::Utility::parseInternetAddressNoThrow("127.0.0.1", 1);
    return std::make_unique<Network::ConnectionSocketImpl>(
        std::make_unique<Network::IoSocketHandleImpl>(fd), address, address);
  }

  ConnectionEnd connectionEnd(os_fd_t fd, EndCounts& counts) {
    ConnectionEnd end;
    end.connection_ = dispatcher_->createServerConnection(
        socketOn(fd), std::make_unique<Network::RawBufferSocket>(), stream_info_);
    filters_.push_back(std::make_shared<TunnelEndFilter>(counts));
    end.connection_->addReadFilter(filters_.back());
    RELEASE_ASSERT(end.connection_->initializeReadFilters(), "");
    return end;
  }

  void advance(std::chrono::milliseconds duration) {
    for (auto elapsed = std::chrono::milliseconds(0); elapsed < duration;
         elapsed += std::chrono::milliseconds(50)) {
      time_system_.advanceTimeAndRun(std::chrono::milliseconds(50), *dispatcher_,
                                     Event::Dispatcher::RunType::NonBlock);
    }
  }

  const bool raised_fd_limit_;
  // Times dispatcher passes, which simulated time cannot.
  Event::RealTimeSystem real_time_; // NO_CHECK_FORMAT(real_time)
  Event::SimulatedTimeSystem time_system_;
  Stats::IsolatedStoreImpl stats_store_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  StreamInfo::StreamInfoImpl stream_info_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Upstream::MockThreadLocalCluster> cluster_;
  BenchOnboarding onboarding_;
  envoy::extensions::bootstrap::reverse_tunnel::upstream_socket_interface::v3::
      UpstreamReverseConnectionSocketInterface socket_interface_config_;
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptor> socket_interface_;
  std::unique_ptr<BootstrapReverseConnection::ReverseTunnelAcceptorExtension> extension_;
  std::unique_ptr<BootstrapReverseConnection::UpstreamSocketManager> socket_manager_;
  Http::Http2::CodecStats::AtomicPtr codec_stats_;
  Random::RandomGeneratorImpl random_;
  NiceMock<Http::MockConnectionCallbacks> client_callbacks_;
  NiceMock<Http::MockServerConnectionCallbacks> server_callbacks_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  envoy::config::core::v3::Http2ProtocolOptions responder_options_;
  envoy::config::core::v3::Http2ProtocolOptions initiator_options_;
  std::vector<std::shared_ptr<TunnelEndFilter>> filters_;
  std::vector<ConnectionEnd> ends_;
  std::vector<size_t> client_ends_;
  EndCounts responder_;
  EndCounts initiator_;
  std::pair<double, double> settle_bytes_{0, 0};
};

BootstrapReverseConnection::TunnelOnboardingResult
BenchOnboarding::onboardTunnel(const std::string& node_id) {
  return test_.connectSlotted(node_id)
             ? BootstrapReverseConnection::TunnelOnboardingResult::Onboarded
             : BootstrapReverseConnection::TunnelOnboardingResult::ConnectFailed;
}

void report(State& state, uint32_t n, std::pair<double, double> bytes, double cpu,
            const EndCounts& responder, const EndCounts& initiator) {
  const double tunnel_seconds = static_cast<double>(n) * kMeasured.count();
  state.counters["responder_bytes_per_tunnel"] = bytes.first;
  state.counters["initiator_bytes_per_tunnel"] = bytes.second;
  // An end's own timer fires are the keepalives the other end saw.
  state.counters["responder_wakeups_per_tunnel_s"] =
      (responder.reads + initiator.peer_timer_fires) / tunnel_seconds;
  state.counters["initiator_wakeups_per_tunnel_s"] =
      (initiator.reads + responder.peer_timer_fires) / tunnel_seconds;
  state.counters["cpu_us_per_tunnel_s"] = cpu * 1e6 / tunnel_seconds;
}

// Tunnels parked with RPING: each RPING interval the responder's send timer fires and it reads the
// echo, and the initiator reads the RPING.
void parkedWithRping(State& state) {
  const uint32_t n = skipExpensiveBenchmarks() ? 10 : state.range(0);
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    TunnelCostTest test;
    const auto bytes = test.parkTunnels(n);
    const double cpu = test.runIdle();
    // The responder's reads are the echoes, one per RPING the initiator read.
    EndCounts responder{test.initiator().peer_timer_fires, 0};
    report(state, n, bytes, cpu, responder, test.initiator());
  }
}
BENCHMARK(parkedWithRping)->Arg(6000)->Arg(10000)->Unit(::benchmark::kMillisecond)->Iterations(1);

// Tunnels onboarded as idle HTTP/2 connections, each end sending PING on its own keepalive timer
// and reading the other end's PING and its own PING's ack.
void onboardedWithHttp2Ping(State& state) {
  const uint32_t n = skipExpensiveBenchmarks() ? 10 : state.range(0);
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    TunnelCostTest test;
    const auto bytes = test.onboardTunnels(n);
    const double cpu = test.runIdle();
    report(state, n, bytes, cpu, test.responder(), test.initiator());
    state.counters["responder_settle_bytes_per_tunnel"] = test.settleBytes().first;
    state.counters["initiator_settle_bytes_per_tunnel"] = test.settleBytes().second;
  }
}
BENCHMARK(onboardedWithHttp2Ping)
    ->Arg(6000)
    ->Arg(10000)
    ->Unit(::benchmark::kMillisecond)
    ->Iterations(1);

// A burst of tunnels that all answer their first RPING within one jitter window and onboard on
// the real answered-echo path of one worker: the floor, back-off, the cluster lookup, the slot and
// the connect, without the cluster's host map and pool.
void onboardingBurst(State& state) {
  const uint32_t n = skipExpensiveBenchmarks() ? 10 : state.range(0);
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    TunnelCostTest test;
    const auto [longest_us, per_tunnel_us] = test.onboardBurst(n);
    state.counters["longest_pass_us"] = longest_us;
    // The dispatcher's time across the whole burst window, divided by the tunnels in it.
    state.counters["dispatcher_us_per_tunnel"] = per_tunnel_us;
  }
}
BENCHMARK(onboardingBurst)->Arg(6000)->Arg(10000)->Unit(::benchmark::kMillisecond)->Iterations(1);

// The back-off check every answered echo of an onboarding tunnel makes, from several workers at
// once, with an empty table and with a thousand held keys.
void backoffCheck(State& state) {
  static BootstrapReverseConnection::TunnelOnboardingBackoff backoff;
  const MonotonicTime now{std::chrono::seconds(100)};
  if (state.thread_index() == 0 && state.range(0) > 0) {
    for (int64_t i = 0; i < state.range(0); ++i) {
      backoff.hold(absl::StrCat("held-", i), now + std::chrono::hours(1), now);
    }
  }
  const std::string key = absl::StrCat("node-", state.thread_index());
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    ::benchmark::DoNotOptimize(backoff.check(key, now));
  }
}
BENCHMARK(backoffCheck)->Arg(0)->Arg(1000)->Threads(1)->Threads(4)->Threads(8);

} // namespace
} // namespace ReverseConnection
} // namespace Extensions
} // namespace Envoy
