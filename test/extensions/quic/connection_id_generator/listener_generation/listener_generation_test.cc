#include <fcntl.h>
#include <sys/file.h>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/safe_memcpy.h"
#include "source/common/network/address_impl.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/bpf.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/listener_generation.h"
#include "source/extensions/quic/connection_id_generator/listener_generation/routing_config.h"

#include "test/mocks/api/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "openssl/siphash.h"
#include "quiche/quic/test_tools/mock_random.h"
#include "quiche/quic/test_tools/quic_test_utils.h"

namespace Envoy {
namespace Quic {
namespace Extensions {
namespace ConnectionIdGenerator {
namespace ListenerGeneration {
namespace {

using testing::_;
using testing::AllOf;
using testing::HasSubstr;
using testing::NiceMock;
using testing::Return;
using testing::StrEq;
using testing::StrictMock;

constexpr uint32_t kConcurrency = 2;
constexpr os_fd_t kSocketFd = 43;
constexpr char kPinDir[] = "/sys/fs/bpf/envoy/0/net:[1]/127_0_0_1:443";
constexpr cid_key kKey = {{0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL}};

struct DecodedConnectionId {
  uint8_t generation;
  uint8_t worker_index;
};

// Decodes a connection id as specified in routing_config.h, unmasked without key.
DecodedConnectionId decode(const std::optional<cid_key>& key,
                           const quic::QuicConnectionId& connection_id) {
  EXPECT_EQ(connection_id.length(), LISTENER_GENERATION_CID_LENGTH);
  const auto* cid = reinterpret_cast<const uint8_t*>(connection_id.data());
  const uint64_t h = key.has_value() ? listener_generation_cid_hash(&*key, cid) : 0;
  return {static_cast<uint8_t>(cid[LISTENER_GENERATION_CID_GENERATION_OFFSET] ^ (h >> 8)),
          static_cast<uint8_t>(cid[LISTENER_GENERATION_CID_WORKER_OFFSET] ^ h)};
}

class MockBpf : public Bpf {
public:
  MOCK_METHOD(absl::StatusOr<Object>, loadObject,
              (absl::Span<const uint8_t>, const char*, absl::Span<const char* const>), (override));
  MOCK_METHOD(absl::StatusOr<ScopedFd>, createReuseportSockArray, (uint32_t, uint32_t, const char*),
              (override));
  MOCK_METHOD(absl::Status, mapLookup, (os_fd_t, absl::Span<const uint8_t>, absl::Span<uint8_t>),
              (override));
  MOCK_METHOD(absl::Status, mapUpdate,
              (os_fd_t, absl::Span<const uint8_t>, absl::Span<const uint8_t>), (override));
  MOCK_METHOD(absl::Status, pin, (os_fd_t, const std::filesystem::path&), (override));
  MOCK_METHOD(absl::Status, pinAll, (const std::filesystem::path&, absl::Span<const Pin>),
              (override));
  MOCK_METHOD(absl::StatusOr<ScopedFd>, getPinned, (const std::filesystem::path&), (override));
  MOCK_METHOD(absl::Status, unpin, (const std::filesystem::path&), (override));
};

MATCHER_P(BytesOf, value, "") {
  const absl::Span<const uint8_t> expected = Bpf::bytes(value);
  return arg.size() == expected.size() && memcmp(arg.data(), expected.data(), arg.size()) == 0;
}

MATCHER(IsGenerationPin, "") { return absl::StartsWith(arg.filename().string(), "generation_"); }

MATCHER_P2(HasPin, name, fd, "") {
  return std::any_of(arg.begin(), arg.end(),
                     [&](const Bpf::Pin& pin) { return pin.name_ == name && pin.fd_ == fd; });
}

class ListenerGenerationFactoryTest : public testing::Test {
protected:
  ListenerGenerationFactoryTest() {
    ON_CALL(os_sys_calls_, open(_, _)).WillByDefault(Return(Api::SysCallIntResult{-1, ENOENT}));
    ON_CALL(static_cast<Network::MockIoHandle&>(listen_socket_->ioHandle()), fdDoNotUse())
        .WillByDefault(Return(kSocketFd));
  }

  // The read end of a pipe stands in for bpf program and map fds.
  static os_fd_t rawPipeFd() {
    int fds[2];
    EXPECT_EQ(::pipe(fds), 0);
    ::close(fds[1]);
    return fds[0];
  }
  static ScopedFd pipeFd() { return ScopedFd(rawPipeFd()); }

  static Bpf::Object makeObject() {
    Bpf::Object object;
    object.program_ = pipeFd();
    object.maps_.push_back(pipeFd());
    object.maps_.push_back(pipeFd());
    object.maps_.push_back(pipeFd());
    return object;
  }

  static std::filesystem::path pinDir() { return std::filesystem::path(kPinDir); }

  static std::filesystem::path generationPin(uint32_t generation) {
    return pinDir() / absl::StrCat("generation_", generation);
  }

  Factory& factory() {
    if (factory_ == nullptr) {
      factory_ = std::make_unique<Factory>(pinDir(), restart_epoch_, masked_, std::move(bpf_owner_),
                                           random_);
    }
    return *factory_;
  }

  // Expects the program to be loaded, its routing config to get the version and its key map a
  // random key.
  void expectLoad() {
    EXPECT_CALL(bpf_, loadObject(_, StrEq("listener_generation_select_socket"), _))
        .WillOnce([this](absl::Span<const uint8_t>, const char*, absl::Span<const char* const>) {
          return absl::StatusOr<Bpf::Object>(std::move(loaded_));
        });
    EXPECT_CALL(bpf_, mapUpdate(loaded_routing_fd_, BytesOf(0u), _))
        .WillOnce([this](os_fd_t, absl::Span<const uint8_t>, absl::Span<const uint8_t> value) {
          routing_config config;
          safeMemcpyUnsafeSrc(&config, value.data());
          EXPECT_EQ(config.version, LISTENER_GENERATION_VERSION);
          EXPECT_EQ(config.masked, masked_);
          EXPECT_FALSE(config.published);
          return absl::OkStatus();
        });
    EXPECT_CALL(random_, RandBytes(_, sizeof(cid_key))).WillOnce([this](void* data, size_t) {
      safeMemcpyUnsafeDst(data, &loaded_key_);
    });
    EXPECT_CALL(bpf_, mapUpdate(loaded_cid_key_fd_, BytesOf(0u), BytesOf(loaded_key_)))
        .WillOnce(Return(absl::OkStatus()));
  }

  void expectKeyRead(os_fd_t key_map_fd, const cid_key& key) {
    EXPECT_CALL(bpf_, mapLookup(key_map_fd, BytesOf(0u), _))
        .WillOnce([key](os_fd_t, absl::Span<const uint8_t>, absl::Span<uint8_t> value) {
          safeMemcpyUnsafeDst(value.data(), &key);
          return absl::OkStatus();
        });
  }

  void expectGetPinnedProgram() {
    EXPECT_CALL(bpf_, getPinned(pinDir() / "prog")).WillOnce([this](const std::filesystem::path&) {
      return absl::StatusOr<ScopedFd>(std::move(pinned_program_));
    });
    EXPECT_CALL(bpf_, getPinned(pinDir() / "generations"))
        .WillOnce([this](const std::filesystem::path&) {
          return absl::StatusOr<ScopedFd>(std::move(pinned_generations_));
        });
    EXPECT_CALL(bpf_, getPinned(pinDir() / "routing"))
        .WillOnce([this](const std::filesystem::path&) {
          return absl::StatusOr<ScopedFd>(std::move(pinned_routing_));
        });
    EXPECT_CALL(bpf_, getPinned(pinDir() / "cid_key"))
        .WillOnce([this](const std::filesystem::path&) {
          return absl::StatusOr<ScopedFd>(std::move(pinned_cid_key_));
        });
  }

  // Expects the next `count` generation pins checked for sockets to be missing.
  void expectGenerationsNotPinned(uint32_t count) {
    EXPECT_CALL(bpf_, getPinned(IsGenerationPin()))
        .Times(count)
        .WillRepeatedly([](const std::filesystem::path&) {
          return absl::StatusOr<ScopedFd>(absl::NotFoundError("not pinned"));
        })
        .RetiresOnSaturation();
  }

  // Takes precedence over an earlier expectGetPinnedProgram() once.
  void expectNothingPinned() {
    EXPECT_CALL(bpf_, getPinned(pinDir() / "prog"))
        .WillOnce(Return(absl::NotFoundError("nothing is pinned")))
        .RetiresOnSaturation();
  }

  // Expects the routing config of the pinned program to be read. A published concurrency of 0
  // means that no generation was published.
  void expectPinnedRouting(uint8_t version, uint8_t published_generation = 0,
                           uint32_t published_concurrency = 0, bool masked = true) {
    EXPECT_CALL(bpf_, mapLookup(pinned_routing_fd_, BytesOf(0u), _))
        .WillOnce([=](os_fd_t, absl::Span<const uint8_t>, absl::Span<uint8_t> value) {
          routing_config config{};
          config.generation = published_generation;
          config.version = version;
          config.masked = masked;
          config.published = published_concurrency != 0;
          config.last_worker_index = static_cast<uint8_t>(published_concurrency - 1);
          safeMemcpyUnsafeDst(value.data(), &config);
          return absl::OkStatus();
        });
  }

  void expectWorkersMap() {
    EXPECT_CALL(bpf_, createReuseportSockArray(LISTENER_GENERATION_MAX_WORKERS, sizeof(uint64_t),
                                               StrEq("workers")))
        .WillOnce([this](uint32_t, uint32_t, const char*) {
          ScopedFd fd = pipeFd();
          worker_sockets_map_fd_ = fd.fd();
          return absl::StatusOr<ScopedFd>(std::move(fd));
        });
  }

  void expectWorkerSocket(uint32_t worker_index, absl::Status status = absl::OkStatus()) {
    EXPECT_CALL(bpf_, mapUpdate(worker_sockets_map_fd_, BytesOf(worker_index),
                                BytesOf(static_cast<uint64_t>(kSocketFd))))
        .WillOnce(Return(status));
  }

  void expectGenerationInserted(os_fd_t generations_fd, uint32_t generation,
                                absl::Status status = absl::OkStatus()) {
    EXPECT_CALL(bpf_, mapUpdate(generations_fd, BytesOf(generation),
                                BytesOf(static_cast<uint32_t>(worker_sockets_map_fd_))))
        .WillOnce(Return(status));
  }

  void expectLock() {
    EXPECT_CALL(os_sys_calls_, open(StrEq(kPinDir), O_RDONLY | O_CLOEXEC))
        .WillOnce([](const char*, int) { return Api::SysCallIntResult{rawPipeFd(), 0}; });
    EXPECT_CALL(os_sys_calls_, flock(_, LOCK_EX))
        .WillOnce(Return(Api::SysCallIntResult{-1, EINTR}))
        .WillOnce(Return(Api::SysCallIntResult{0, 0}));
  }

  // Expects the first worker socket to claim the generation.
  void expectClaim(os_fd_t generations_fd, uint32_t generation) {
    expectWorkerSocket(0);
    expectLock();
    EXPECT_CALL(bpf_, pin(worker_sockets_map_fd_, generationPin(generation)))
        .WillOnce(Return(absl::OkStatus()));
    expectGenerationInserted(generations_fd, generation);
  }

  // With `serving`, the published generation still holds sockets.
  void initializePinned(uint8_t published_generation, bool serving = false) {
    expectGetPinnedProgram();
    expectPinnedRouting(LISTENER_GENERATION_VERSION, published_generation,
                        serving ? kConcurrency : 0, masked_);
    if (masked_) {
      expectKeyRead(pinned_cid_key_fd_, kKey);
    }
    if (serving) {
      EXPECT_CALL(bpf_, getPinned(generationPin(published_generation)))
          .WillOnce([this](const std::filesystem::path&) {
            return absl::StatusOr<ScopedFd>(std::move(serving_pin_));
          });
      EXPECT_CALL(bpf_, mapLookup(serving_pin_fd_, BytesOf(0u), _))
          .WillOnce(Return(absl::OkStatus()));
    } else {
      expectGenerationsNotPinned(LISTENER_GENERATION_NUM_GENERATIONS);
    }
    expectWorkersMap();
    ASSERT_OK(factory().createCompatibleLinuxBpfSocketOption(kConcurrency));
  }

  // Expects a publish to read the routing config under the lock.
  void expectPublishedRouting(const routing_config& published) {
    expectLock();
    EXPECT_CALL(bpf_, mapLookup(pinned_routing_fd_, BytesOf(0u), _))
        .WillOnce([published](os_fd_t, absl::Span<const uint8_t>, absl::Span<uint8_t> value) {
          safeMemcpyUnsafeDst(value.data(), &published);
          return absl::OkStatus();
        });
  }

  void expectPublish(uint8_t generation, const routing_config& published = {}) {
    expectPublishedRouting(published);
    EXPECT_CALL(bpf_, mapUpdate(pinned_routing_fd_, BytesOf(0u), _))
        .WillOnce([generation, this](os_fd_t, absl::Span<const uint8_t>,
                                     absl::Span<const uint8_t> value) {
          routing_config config;
          safeMemcpyUnsafeSrc(&config, value.data());
          EXPECT_EQ(config.generation, generation);
          EXPECT_EQ(config.version, LISTENER_GENERATION_VERSION);
          EXPECT_EQ(config.restart_epoch, restart_epoch_);
          EXPECT_EQ(config.masked, masked_);
          EXPECT_TRUE(config.published);
          EXPECT_EQ(config.last_worker_index, kConcurrency - 1);
          return absl::OkStatus();
        });
  }

  // Registers both worker sockets of a listener whose generation 2 is published once a worker
  // starts, since generation 1 serves.
  void registerWhileGenerationServes() {
    initializePinned(/*published_generation=*/1, /*serving=*/true);
    expectClaim(pinned_generations_fd_, /*generation=*/2);
    EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
    expectWorkerSocket(1);
    EXPECT_OK(factory().registerWorkerSocket(1, *listen_socket_));
  }

  NiceMock<quic::test::MockRandom> random_;
  NiceMock<Api::MockOsSysCalls> os_sys_calls_;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_sys_calls_injector_{&os_sys_calls_};
  std::unique_ptr<StrictMock<MockBpf>> bpf_owner_{std::make_unique<StrictMock<MockBpf>>()};
  StrictMock<MockBpf>& bpf_{*bpf_owner_};
  std::shared_ptr<NiceMock<Network::MockListenSocket>> listen_socket_{
      std::make_shared<NiceMock<Network::MockListenSocket>>()};

  Bpf::Object loaded_{makeObject()};
  const os_fd_t loaded_program_fd_{loaded_.program_.fd()};
  const os_fd_t loaded_generations_fd_{loaded_.maps_[0].fd()};
  const os_fd_t loaded_routing_fd_{loaded_.maps_[1].fd()};
  const os_fd_t loaded_cid_key_fd_{loaded_.maps_[2].fd()};
  const cid_key loaded_key_{{0x0123456789abcdefULL, 0xfedcba9876543210ULL}};
  ScopedFd pinned_program_{pipeFd()};
  ScopedFd pinned_generations_{pipeFd()};
  ScopedFd pinned_routing_{pipeFd()};
  ScopedFd pinned_cid_key_{pipeFd()};
  const os_fd_t pinned_program_fd_{pinned_program_.fd()};
  const os_fd_t pinned_generations_fd_{pinned_generations_.fd()};
  const os_fd_t pinned_routing_fd_{pinned_routing_.fd()};
  const os_fd_t pinned_cid_key_fd_{pinned_cid_key_.fd()};
  ScopedFd generation_pin_{pipeFd()};
  const os_fd_t generation_pin_fd_{generation_pin_.fd()};
  ScopedFd serving_pin_{pipeFd()};
  const os_fd_t serving_pin_fd_{serving_pin_.fd()};
  os_fd_t worker_sockets_map_fd_{INVALID_SOCKET};

  uint32_t restart_epoch_{0};
  bool masked_{true};
  std::unique_ptr<Factory> factory_;
};

TEST_F(ListenerGenerationFactoryTest, PinsLoadedProgram) {
  expectNothingPinned();
  expectLoad();
  EXPECT_CALL(bpf_, pinAll(pinDir(), AllOf(HasPin("prog", loaded_program_fd_),
                                           HasPin("cid_key", loaded_cid_key_fd_))))
      .WillOnce(Return(absl::OkStatus()));
  expectKeyRead(loaded_cid_key_fd_, loaded_key_);
  expectWorkersMap();
  expectGenerationsNotPinned(LISTENER_GENERATION_NUM_GENERATIONS);

  const auto option = factory().createCompatibleLinuxBpfSocketOption(kConcurrency);
  ASSERT_OK(option);
  EXPECT_NE(*option, nullptr);

  expectClaim(loaded_generations_fd_, /*generation=*/1);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
}

// Outside serve mode an instance next to a serving one must not take over its reuseport group.
TEST(ListenerGenerationInertFactoryTest, LeavesKernelAndSocketsAlone) {
  NiceMock<quic::test::MockRandom> random;
  Factory factory(std::filesystem::path(), /*restart_epoch=*/0, /*masked=*/true, /*bpf=*/nullptr,
                  random);
  StrictMock<Network::MockListenSocket> socket;

  const auto option = factory.createCompatibleLinuxBpfSocketOption(kConcurrency);
  ASSERT_OK(option);
  EXPECT_TRUE((*option)->setOption(socket, envoy::config::core::v3::SocketOption::STATE_BOUND));
  EXPECT_FALSE((*option)
                   ->getOptionDetails(socket, envoy::config::core::v3::SocketOption::STATE_BOUND)
                   .has_value());
  std::vector<uint8_t> hash_key;
  (*option)->hashKey(hash_key);
  EXPECT_TRUE(hash_key.empty());
  EXPECT_TRUE((*option)->isSupported());

  EXPECT_OK(factory.registerWorkerSocket(0, socket));
  EXPECT_NE(factory.createQuicConnectionIdGenerator(0), nullptr);
}

class ListenerGenerationClaimTest
    : public ListenerGenerationFactoryTest,
      public testing::WithParamInterface<std::tuple<uint8_t, uint8_t>> {};

INSTANTIATE_TEST_SUITE_P(Generations, ListenerGenerationClaimTest,
                         testing::Values(std::make_tuple(0, 1), std::make_tuple(255, 0)));

TEST_P(ListenerGenerationClaimTest, AdoptsPinnedProgramAndClaimsNextGeneration) {
  const auto [published_generation, generation] = GetParam();
  initializePinned(published_generation);

  expectClaim(pinned_generations_fd_, generation);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));

  const auto cid = factory().createQuicConnectionIdGenerator(1)->GenerateNextConnectionId(
      quic::test::TestConnectionId(0x1234));
  ASSERT_TRUE(cid.has_value());
  // The generators use the key of the adopted program.
  const DecodedConnectionId decoded = decode(kKey, *cid);
  EXPECT_EQ(decoded.generation, generation);
  EXPECT_EQ(decoded.worker_index, 1);
}

TEST_F(ListenerGenerationFactoryTest, UnmaskedAdoptsUnmaskedProgram) {
  masked_ = false;
  initializePinned(/*published_generation=*/0);

  expectClaim(pinned_generations_fd_, /*generation=*/1);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));

  const auto cid = factory().createQuicConnectionIdGenerator(1)->GenerateNextConnectionId(
      quic::test::TestConnectionId(0x1234));
  ASSERT_TRUE(cid.has_value());
  const DecodedConnectionId decoded = decode(std::nullopt, *cid);
  EXPECT_EQ(decoded.generation, 1);
  EXPECT_EQ(decoded.worker_index, 1);
}

// A pinned program of another version or masking.
class ListenerGenerationIncompatibleTest
    : public ListenerGenerationFactoryTest,
      public testing::WithParamInterface<std::tuple<uint8_t, bool>> {
protected:
  void expectIncompatibleRouting(uint8_t published_generation = 0,
                                 uint32_t published_concurrency = 0) {
    const auto [version, masked] = GetParam();
    expectPinnedRouting(version, published_generation, published_concurrency, masked);
  }
};

INSTANTIATE_TEST_SUITE_P(VersionOrMasking, ListenerGenerationIncompatibleTest,
                         testing::Values(std::make_tuple(LISTENER_GENERATION_VERSION + 1, true),
                                         std::make_tuple(LISTENER_GENERATION_VERSION, false)));

// Kept while any generation has sockets.
TEST_P(ListenerGenerationIncompatibleTest, InUseRequiresFullRestart) {
  expectGetPinnedProgram();
  expectIncompatibleRouting(/*published_generation=*/1, kConcurrency);
  EXPECT_CALL(bpf_, getPinned(generationPin(1))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(serving_pin_));
  });
  EXPECT_CALL(bpf_, mapLookup(serving_pin_fd_, BytesOf(0u), _)).WillOnce(Return(absl::OkStatus()));

  const auto option = factory().createCompatibleLinuxBpfSocketOption(kConcurrency);
  EXPECT_THAT(option, StatusHelpers::HasStatusCode(absl::StatusCode::kFailedPrecondition));
  EXPECT_THAT(option, StatusHelpers::HasStatusMessage(HasSubstr("requires a full restart")));
}

TEST_P(ListenerGenerationIncompatibleTest, ReplacedWhenUnused) {
  expectGetPinnedProgram();
  expectIncompatibleRouting();
  expectLoad();
  EXPECT_CALL(bpf_, unpin(pinDir())).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(bpf_, pinAll(pinDir(), HasPin("prog", loaded_program_fd_)))
      .WillOnce(Return(absl::OkStatus()));
  expectKeyRead(loaded_cid_key_fd_, loaded_key_);
  expectWorkersMap();
  // Checked before replacing the pins, then for publishing.
  expectGenerationsNotPinned(2 * LISTENER_GENERATION_NUM_GENERATIONS);

  EXPECT_OK(factory().createCompatibleLinuxBpfSocketOption(kConcurrency));
}

// Envoy never leaves an incomplete pin directory, one changed by hand is left alone.
TEST_F(ListenerGenerationFactoryTest, IncompletePinFails) {
  expectNothingPinned();
  expectNothingPinned();
  expectLoad();
  EXPECT_CALL(bpf_, pinAll(pinDir(), _))
      .WillOnce(Return(absl::AlreadyExistsError("already pinned")));

  EXPECT_THAT(factory().createCompatibleLinuxBpfSocketOption(kConcurrency),
              StatusHelpers::HasStatusCode(absl::StatusCode::kNotFound));
}

// Pins that fail to open aren't replaced, they may be in use.
TEST_F(ListenerGenerationFactoryTest, KeepsPinsThatFailToOpen) {
  EXPECT_CALL(bpf_, getPinned(pinDir() / "prog"))
      .WillOnce(Return(absl::ResourceExhaustedError("bpf_obj_get: Too many open files")));

  EXPECT_THAT(factory().createCompatibleLinuxBpfSocketOption(kConcurrency),
              StatusHelpers::HasStatusCode(absl::StatusCode::kResourceExhausted));
}

TEST_F(ListenerGenerationFactoryTest, ClaimSkipsGenerationInUse) {
  initializePinned(/*published_generation=*/1);

  expectWorkerSocket(0);
  expectLock();
  EXPECT_CALL(bpf_, pin(worker_sockets_map_fd_, generationPin(2)))
      .WillOnce(Return(absl::AlreadyExistsError("already pinned")));
  EXPECT_CALL(bpf_, getPinned(generationPin(2))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(generation_pin_));
  });
  EXPECT_CALL(bpf_, mapLookup(generation_pin_fd_, BytesOf(0u), _))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(bpf_, pin(worker_sockets_map_fd_, generationPin(3)))
      .WillOnce(Return(absl::OkStatus()));
  expectGenerationInserted(pinned_generations_fd_, 3);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
}

TEST_F(ListenerGenerationFactoryTest, ClaimReplacesGenerationOfExitedInstance) {
  initializePinned(/*published_generation=*/1);

  expectWorkerSocket(0);
  expectLock();
  EXPECT_CALL(bpf_, pin(worker_sockets_map_fd_, generationPin(2)))
      .WillOnce(Return(absl::AlreadyExistsError("already pinned")))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(bpf_, getPinned(generationPin(2))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(generation_pin_));
  });
  // The exited instance closed its sockets.
  EXPECT_CALL(bpf_, mapLookup(generation_pin_fd_, _, _))
      .Times(LISTENER_GENERATION_MAX_WORKERS)
      .WillRepeatedly(Return(absl::NotFoundError("no value for the key")));
  EXPECT_CALL(bpf_, unpin(generationPin(2))).WillOnce(Return(absl::OkStatus()));
  expectGenerationInserted(pinned_generations_fd_, 2);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
}

TEST_F(ListenerGenerationFactoryTest, ClaimFailsWithAllGenerationsInUse) {
  initializePinned(/*published_generation=*/1);

  expectWorkerSocket(0);
  expectLock();
  EXPECT_CALL(bpf_, pin(worker_sockets_map_fd_, _))
      .Times(LISTENER_GENERATION_NUM_GENERATIONS)
      .WillRepeatedly(Return(absl::AlreadyExistsError("already pinned")));
  EXPECT_CALL(bpf_, getPinned(_))
      .Times(LISTENER_GENERATION_NUM_GENERATIONS)
      .WillRepeatedly(
          [](const std::filesystem::path&) { return absl::StatusOr<ScopedFd>(pipeFd()); });
  EXPECT_CALL(bpf_, mapLookup(_, BytesOf(0u), _))
      .Times(LISTENER_GENERATION_NUM_GENERATIONS)
      .WillRepeatedly(Return(absl::OkStatus()));
  EXPECT_THAT(factory().registerWorkerSocket(0, *listen_socket_),
              StatusHelpers::HasStatusCode(absl::StatusCode::kResourceExhausted));
}

TEST_F(ListenerGenerationFactoryTest, LockFailurePropagates) {
  initializePinned(/*published_generation=*/1);

  expectWorkerSocket(0);
  EXPECT_CALL(os_sys_calls_, open(StrEq(kPinDir), _))
      .WillOnce(Return(Api::SysCallIntResult{-1, EACCES}));
  EXPECT_THAT(factory().registerWorkerSocket(0, *listen_socket_),
              StatusHelpers::HasStatusCode(absl::StatusCode::kPermissionDenied));
}

TEST_F(ListenerGenerationFactoryTest, FlockFailurePropagates) {
  initializePinned(/*published_generation=*/1);

  expectWorkerSocket(0);
  EXPECT_CALL(os_sys_calls_, open(StrEq(kPinDir), _)).WillOnce([](const char*, int) {
    return Api::SysCallIntResult{rawPipeFd(), 0};
  });
  EXPECT_CALL(os_sys_calls_, flock(_, LOCK_EX)).WillOnce(Return(Api::SysCallIntResult{-1, ENOLCK}));
  EXPECT_THAT(factory().registerWorkerSocket(0, *listen_socket_),
              StatusHelpers::HasStatusMessage(HasSubstr("flock")));
}

TEST_F(ListenerGenerationFactoryTest, GenerationPinFailurePropagates) {
  initializePinned(/*published_generation=*/1);

  expectWorkerSocket(0);
  expectLock();
  EXPECT_CALL(bpf_, pin(worker_sockets_map_fd_, generationPin(2)))
      .WillOnce(Return(absl::InternalError("bpf_obj_pin failed")));
  EXPECT_THAT(factory().registerWorkerSocket(0, *listen_socket_),
              StatusHelpers::HasStatusMessage(HasSubstr("bpf_obj_pin failed")));
}

// While generation 1 serves new connections, a warming listener registers its sockets without
// publishing. The first worker to start publishes, before any worker stops the replaced listener.
TEST_F(ListenerGenerationFactoryTest, PublishesRoutingConfigWhenFirstWorkerStarts) {
  registerWhileGenerationServes();

  expectPublish(2);
  factory().createQuicConnectionIdGenerator(0);
  factory().createQuicConnectionIdGenerator(1);
}

TEST_F(ListenerGenerationFactoryTest, PublishesOnRegistrationWithoutPublishedGeneration) {
  initializePinned(/*published_generation=*/0);

  expectClaim(pinned_generations_fd_, /*generation=*/1);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
  expectWorkerSocket(1);
  expectPublish(1);
  EXPECT_OK(factory().registerWorkerSocket(1, *listen_socket_));

  // Starting the workers publishes nothing more.
  factory().createQuicConnectionIdGenerator(0);
  factory().createQuicConnectionIdGenerator(1);
}

TEST_F(ListenerGenerationFactoryTest, PublishesOnRegistrationWhenPublishedGenerationExited) {
  expectGetPinnedProgram();
  expectPinnedRouting(LISTENER_GENERATION_VERSION, /*published_generation=*/1, kConcurrency);
  expectKeyRead(pinned_cid_key_fd_, kKey);
  expectWorkersMap();
  expectGenerationsNotPinned(LISTENER_GENERATION_NUM_GENERATIONS - 1);
  EXPECT_CALL(bpf_, getPinned(generationPin(1))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(serving_pin_));
  });
  // The exited instance closed its sockets.
  EXPECT_CALL(bpf_, mapLookup(serving_pin_fd_, _, _))
      .Times(LISTENER_GENERATION_MAX_WORKERS)
      .WillRepeatedly(Return(absl::NotFoundError("no value for the key")));
  ASSERT_OK(factory().createCompatibleLinuxBpfSocketOption(kConcurrency));

  expectClaim(pinned_generations_fd_, /*generation=*/2);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
  expectWorkerSocket(1);
  expectPublish(2);
  EXPECT_OK(factory().registerWorkerSocket(1, *listen_socket_));
}

// A hot restart child published generation 2 and exited, its parent's generation 1 still accepts.
TEST_F(ListenerGenerationFactoryTest, PublishesWhenFirstWorkerStartsWhileEarlierGenerationServes) {
  expectGetPinnedProgram();
  expectPinnedRouting(LISTENER_GENERATION_VERSION, /*published_generation=*/2, kConcurrency);
  expectKeyRead(pinned_cid_key_fd_, kKey);
  expectWorkersMap();
  EXPECT_CALL(bpf_, getPinned(generationPin(2))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(serving_pin_));
  });
  EXPECT_CALL(bpf_, mapLookup(serving_pin_fd_, _, _))
      .Times(LISTENER_GENERATION_MAX_WORKERS)
      .WillRepeatedly(Return(absl::NotFoundError("no value for the key")));
  EXPECT_CALL(bpf_, getPinned(generationPin(1))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(generation_pin_));
  });
  EXPECT_CALL(bpf_, mapLookup(generation_pin_fd_, BytesOf(0u), _))
      .WillOnce(Return(absl::OkStatus()));
  ASSERT_OK(factory().createCompatibleLinuxBpfSocketOption(kConcurrency));

  expectClaim(pinned_generations_fd_, /*generation=*/3);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
  expectWorkerSocket(1);
  EXPECT_OK(factory().registerWorkerSocket(1, *listen_socket_));

  expectPublish(3);
  factory().createQuicConnectionIdGenerator(0);
}

// An LDS update in a hot restart parent after its child published.
TEST_F(ListenerGenerationFactoryTest, DoesNotPublishOverServingGenerationOfLaterEpoch) {
  registerWhileGenerationServes();

  expectPublishedRouting({.generation = 3,
                          .version = LISTENER_GENERATION_VERSION,
                          .published = 1,
                          .last_worker_index = kConcurrency - 1,
                          .restart_epoch = 1});
  EXPECT_CALL(bpf_, getPinned(generationPin(3))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(generation_pin_));
  });
  EXPECT_CALL(bpf_, mapLookup(generation_pin_fd_, BytesOf(0u), _))
      .WillOnce(Return(absl::OkStatus()));
  factory().createQuicConnectionIdGenerator(0);
}

// A restart from the pins left by a later epoch.
TEST_F(ListenerGenerationFactoryTest, PublishesOverExitedGenerationOfLaterEpoch) {
  registerWhileGenerationServes();

  EXPECT_CALL(bpf_, getPinned(generationPin(3))).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(generation_pin_));
  });
  EXPECT_CALL(bpf_, mapLookup(generation_pin_fd_, _, _))
      .Times(LISTENER_GENERATION_MAX_WORKERS)
      .WillRepeatedly(Return(absl::NotFoundError("no value for the key")));
  expectPublish(2, {.generation = 3,
                    .version = LISTENER_GENERATION_VERSION,
                    .published = 1,
                    .last_worker_index = kConcurrency - 1,
                    .restart_epoch = 1});
  factory().createQuicConnectionIdGenerator(0);
}

// A hot restart child publishes over its parent.
TEST_F(ListenerGenerationFactoryTest, PublishesOverEarlierEpoch) {
  restart_epoch_ = 2;
  registerWhileGenerationServes();

  expectPublish(2, {.generation = 1,
                    .version = LISTENER_GENERATION_VERSION,
                    .published = 1,
                    .last_worker_index = kConcurrency - 1,
                    .restart_epoch = 1});
  factory().createQuicConnectionIdGenerator(0);
}

TEST_F(ListenerGenerationFactoryTest, PublishOnRegistrationFailurePropagates) {
  initializePinned(/*published_generation=*/0);

  expectClaim(pinned_generations_fd_, /*generation=*/1);
  EXPECT_OK(factory().registerWorkerSocket(0, *listen_socket_));
  expectWorkerSocket(1);
  expectPublishedRouting({});
  EXPECT_CALL(bpf_, mapUpdate(pinned_routing_fd_, BytesOf(0u), _))
      .WillOnce(Return(absl::InternalError("bpf_map_update_elem failed")));
  EXPECT_THAT(factory().registerWorkerSocket(1, *listen_socket_),
              StatusHelpers::HasStatusMessage(HasSubstr("bpf_map_update_elem failed")));
}

TEST_F(ListenerGenerationFactoryTest, RoutingConfigPublishFailureCrashes) {
  registerWhileGenerationServes();

  // Opening the pin directory for the lock fails.
  EXPECT_DEATH(factory().createQuicConnectionIdGenerator(0), "publishing generation 2: open");
}

TEST_F(ListenerGenerationFactoryTest, WorkerRegistrationFailurePropagates) {
  initializePinned(/*published_generation=*/0);

  expectWorkerSocket(0, absl::InternalError("bpf_map_update_elem failed"));
  const absl::Status status = factory().registerWorkerSocket(0, *listen_socket_);
  EXPECT_THAT(status, StatusHelpers::HasStatusCode(absl::StatusCode::kInternal));
  EXPECT_THAT(status, StatusHelpers::HasStatusMessage(HasSubstr("bpf_map_update_elem failed")));
}

TEST_F(ListenerGenerationFactoryTest, UnsupportedEbpfRejectsListener) {
  expectNothingPinned();
  EXPECT_CALL(bpf_, loadObject(_, _, _))
      .WillOnce(Return(absl::UnimplementedError("eBPF is not supported on this platform")));

  const auto option = factory().createCompatibleLinuxBpfSocketOption(kConcurrency);
  EXPECT_THAT(option, StatusHelpers::HasStatusCode(absl::StatusCode::kFailedPrecondition));
}

TEST_F(ListenerGenerationFactoryTest, PinFailurePropagates) {
  expectNothingPinned();
  expectLoad();
  EXPECT_CALL(bpf_, pinAll(pinDir(), _))
      .WillOnce(Return(absl::InternalError("bpf_obj_pin failed")));

  const auto option = factory().createCompatibleLinuxBpfSocketOption(kConcurrency);
  EXPECT_THAT(option, StatusHelpers::HasStatusCode(absl::StatusCode::kInternal));
  EXPECT_THAT(option, StatusHelpers::HasStatusMessage(HasSubstr("bpf_obj_pin failed")));
}

// Another instance pinned its program between the lookup and the pin.
TEST_F(ListenerGenerationFactoryTest, AdoptsProgramPinnedMeanwhile) {
  expectGetPinnedProgram();
  expectNothingPinned();
  expectLoad();
  EXPECT_CALL(bpf_, pinAll(pinDir(), _))
      .WillOnce(Return(absl::AlreadyExistsError("already pinned")));
  expectPinnedRouting(LISTENER_GENERATION_VERSION);
  expectKeyRead(pinned_cid_key_fd_, kKey);
  expectWorkersMap();
  expectGenerationsNotPinned(LISTENER_GENERATION_NUM_GENERATIONS);

  EXPECT_OK(factory().createCompatibleLinuxBpfSocketOption(kConcurrency));
}

TEST_F(ListenerGenerationFactoryTest, PinnedProgramOpenFailurePropagates) {
  EXPECT_CALL(bpf_, getPinned(pinDir() / "prog")).WillOnce([this](const std::filesystem::path&) {
    return absl::StatusOr<ScopedFd>(std::move(pinned_program_));
  });
  EXPECT_CALL(bpf_, getPinned(pinDir() / "generations"))
      .WillOnce(Return(absl::PermissionDeniedError("bpf_obj_get failed")));

  const auto option = factory().createCompatibleLinuxBpfSocketOption(kConcurrency);
  EXPECT_THAT(option, StatusHelpers::HasStatusCode(absl::StatusCode::kPermissionDenied));
  EXPECT_THAT(option, StatusHelpers::HasStatusMessage(HasSubstr("bpf_obj_get failed")));
}

TEST_F(ListenerGenerationFactoryTest, RoutingConfigLookupFailurePropagates) {
  expectGetPinnedProgram();
  EXPECT_CALL(bpf_, mapLookup(pinned_routing_fd_, _, _))
      .WillOnce(Return(absl::InternalError("bpf_map_lookup_elem failed")));

  const auto option = factory().createCompatibleLinuxBpfSocketOption(kConcurrency);
  EXPECT_THAT(option, StatusHelpers::HasStatusMessage(HasSubstr("bpf_map_lookup_elem failed")));
}

TEST_F(ListenerGenerationFactoryTest, GenerationMapCreationFailurePropagates) {
  expectGetPinnedProgram();
  expectPinnedRouting(LISTENER_GENERATION_VERSION);
  expectKeyRead(pinned_cid_key_fd_, kKey);
  EXPECT_CALL(bpf_, createReuseportSockArray(_, _, _))
      .WillOnce(Return(absl::InternalError("bpf_map_create failed")));

  const auto option = factory().createCompatibleLinuxBpfSocketOption(kConcurrency);
  EXPECT_THAT(option, StatusHelpers::HasStatusMessage(HasSubstr("bpf_map_create failed")));
}

TEST_F(ListenerGenerationFactoryTest, GenerationMapInsertFailurePropagates) {
  initializePinned(/*published_generation=*/0);

  expectWorkerSocket(0);
  expectLock();
  EXPECT_CALL(bpf_, pin(worker_sockets_map_fd_, generationPin(1)))
      .WillOnce(Return(absl::OkStatus()));
  expectGenerationInserted(pinned_generations_fd_, 1,
                           absl::InternalError("bpf_map_update_elem failed"));
  EXPECT_THAT(factory().registerWorkerSocket(0, *listen_socket_),
              StatusHelpers::HasStatusMessage(HasSubstr("bpf_map_update_elem failed")));
}

TEST(ListenerGenerationSelectorTest, KeepsPacketOnReceivingWorker) {
  NiceMock<quic::test::MockRandom> random;
  Factory factory(std::filesystem::path(), /*restart_epoch=*/0, /*masked=*/true,
                  std::make_unique<StrictMock<MockBpf>>(), random);
  const auto selector = factory.getCompatibleConnectionIdWorkerSelector(/*concurrency=*/2);

  Buffer::OwnedImpl packet("\x00\x01\x02\x03\x04\x05\x06\x07\x08\x00\x01", 11);
  EXPECT_EQ(selector(packet, 1), 1);
}

TEST(ListenerGenerationPinPathTest, NamesPinAfterBaseIdNetworkNamespaceAndAddress) {
  EXPECT_EQ(makePinPath("/sys/fs/bpf/envoy", 7, 4026531840,
                        Network::Address::Ipv4Instance("127.0.0.1", 443)),
            std::filesystem::path("/sys/fs/bpf/envoy/7/net:[4026531840]/127_0_0_1:443"));
}

constexpr cid_key kCounterKey = {{0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL}};

void expectCounterKey(quic::test::MockRandom& random) {
  EXPECT_CALL(random, RandUint64())
      .WillOnce(Return(kCounterKey.k[0]))
      .WillOnce(Return(kCounterKey.k[1]));
}

void expectConnectionId(const std::optional<quic::QuicConnectionId>& cid, uint64_t counter,
                        const std::optional<cid_key>& key = kKey) {
  ASSERT_TRUE(cid.has_value());
  ASSERT_EQ(cid->length(), LISTENER_GENERATION_CID_LENGTH);
  const uint64_t k[2] = {kCounterKey.k[0], kCounterKey.k[1]};
  uint64_t random_bytes;
  safeMemcpyUnsafeSrc(&random_bytes, cid->data());
  EXPECT_EQ(random_bytes,
            SIPHASH_24(k, reinterpret_cast<const uint8_t*>(&counter), sizeof(counter)));
  const DecodedConnectionId decoded = decode(key, *cid);
  EXPECT_EQ(decoded.generation, 3);
  EXPECT_EQ(decoded.worker_index, 7);
}

class ListenerGenerationMaskingTest : public testing::TestWithParam<std::optional<cid_key>> {};

INSTANTIATE_TEST_SUITE_P(MaskedOrNot, ListenerGenerationMaskingTest,
                         testing::Values(kKey, std::nullopt));

TEST_P(ListenerGenerationMaskingTest, IssuesGenerationAndWorkerIndex) {
  testing::StrictMock<quic::test::MockRandom> random;
  expectCounterKey(random);
  ListenerGenerationConnectionIdGenerator generator(random, GetParam(), /*generation=*/3,
                                                    /*worker_index=*/7);

  expectConnectionId(generator.GenerateNextConnectionId(quic::test::TestConnectionId(0x1234)), 0,
                     GetParam());
  expectConnectionId(generator.GenerateNextConnectionId(quic::test::TestConnectionId(0x1234)), 1,
                     GetParam());
}

// A client chosen connection ID of the issued length is replaced too.
TEST(ListenerGenerationConnectionIdGeneratorTest, ReplacesClientConnectionId) {
  testing::StrictMock<quic::test::MockRandom> random;
  expectCounterKey(random);
  ListenerGenerationConnectionIdGenerator generator(random, kKey, /*generation=*/3,
                                                    /*worker_index=*/7);
  const std::string bytes(LISTENER_GENERATION_CID_LENGTH, '\x55');

  expectConnectionId(
      generator.MaybeReplaceConnectionId(quic::QuicConnectionId(bytes.data(), bytes.size()),
                                         quic::ParsedQuicVersion::RFCv1()),
      0);
}

TEST(ListenerGenerationConnectionIdGeneratorTest, KeepsNonIetfConnectionId) {
  testing::StrictMock<quic::test::MockRandom> random;
  expectCounterKey(random);
  ListenerGenerationConnectionIdGenerator generator(random, kKey, /*generation=*/3,
                                                    /*worker_index=*/7);
  EXPECT_FALSE(generator
                   .MaybeReplaceConnectionId(quic::test::TestConnectionId(0x1234),
                                             quic::ParsedQuicVersion::Q046())
                   .has_value());
}

} // namespace
} // namespace ListenerGeneration
} // namespace ConnectionIdGenerator
} // namespace Extensions
} // namespace Quic
} // namespace Envoy
