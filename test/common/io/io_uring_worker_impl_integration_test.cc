#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <queue>
#include <string>
#include <utility>

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/io/io_uring_worker_impl.h"
#include "source/common/network/address_impl.h"

#include "test/test_common/test_time.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Io {
namespace {

class IoUringSocketTestImpl : public IoUringSocketEntry {
public:
  IoUringSocketTestImpl(os_fd_t fd, IoUringWorkerImpl& parent)
      : IoUringSocketEntry(fd, parent, [](uint32_t) { return absl::OkStatus(); }, false) {}

  void onAccept(Request* req, int32_t result, bool injected) override {
    IoUringSocketEntry::onAccept(req, result, injected);
    accept_result_ = result;
    is_accept_injected_completion_ = injected;
    nr_completion_++;
  }
  void onConnect(Request* req, int32_t result, bool injected) override {
    IoUringSocketEntry::onConnect(req, result, injected);
    connect_result_ = result;
    is_connect_injected_completion_ = injected;
    nr_completion_++;
  }
  void onRead(Request* req, int32_t result, bool injected) override {
    IoUringSocketEntry::onRead(req, result, injected);
    read_result_ = result;
    is_read_injected_completion_ = injected;
    nr_completion_++;
  }
  void onWrite(Request* req, int32_t result, bool injected) override {
    IoUringSocketEntry::onWrite(req, result, injected);
    write_result_ = result;
    is_write_injected_completion_ = injected;
    nr_completion_++;
  }
  void onClose(Request* req, int32_t result, bool injected) override {
    IoUringSocketEntry::onClose(req, result, injected);
    close_result_ = result;
    is_close_injected_completion_ = injected;
    nr_completion_++;
  }
  void onCancel(Request* req, int32_t result, bool injected) override {
    IoUringSocketEntry::onCancel(req, result, injected);
    cancel_result_ = result;
    is_cancel_injected_completion_ = injected;
    nr_completion_++;
  }
  void onShutdown(Request* req, int32_t result, bool injected) override {
    IoUringSocketEntry::onShutdown(req, result, injected);
    shutdown_result_ = result;
    is_shutdown_injected_completion_ = injected;
    nr_completion_++;
  }

  void cleanupForTest() { cleanup(); }

  void write(Buffer::Instance&) override {}
  uint64_t write(const Buffer::RawSlice*, uint64_t) override { return 0; }
  void shutdown(int) override {}

  int32_t accept_result_{-1};
  bool is_accept_injected_completion_{false};
  int32_t connect_result_{-1};
  bool is_connect_injected_completion_{false};
  int32_t read_result_{-1};
  bool is_read_injected_completion_{false};
  int32_t write_result_{-1};
  bool is_write_injected_completion_{false};
  int32_t nr_completion_{0};
  int32_t close_result_{-1};
  bool is_close_injected_completion_{false};
  int32_t cancel_result_{-1};
  bool is_cancel_injected_completion_{false};
  int32_t shutdown_result_{-1};
  bool is_shutdown_injected_completion_{false};
};

class IoUringBackpressureTestSocket : public IoUringServerSocket {
public:
  IoUringBackpressureTestSocket(os_fd_t fd, IoUringWorkerImpl& worker, Event::FileReadyCb cb)
      : IoUringServerSocket(fd, worker, std::move(cb), 1000, 131072, 16384, false) {}

  bool receiveStopped() const { return read_req_ == nullptr && read_cancel_req_ == nullptr; }
};

class IoUringWorkerTestImpl : public IoUringWorkerImpl {
public:
  IoUringWorkerTestImpl(IoUringPtr io_uring_instance, Event::Dispatcher& dispatcher)
      : IoUringWorkerImpl(std::move(io_uring_instance), 8192, 1000, 131072, 16384, dispatcher) {}

  IoUringSocket& addTestSocket(os_fd_t fd) {
    return addSocket(std::make_unique<IoUringSocketTestImpl>(fd, *this));
  }

  const std::list<IoUringSocketEntryPtr>& getSockets() const { return sockets_; }

  IoUringBackpressureTestSocket& addBackpressureSocket(os_fd_t fd, Event::FileReadyCb cb) {
    auto socket = std::make_unique<IoUringBackpressureTestSocket>(fd, *this, std::move(cb));
    auto& socket_ref = *socket;
    addSocket(std::move(socket));
    return socket_ref;
  }
};

class IoUringWorkerIntegrationTest : public testing::Test {
protected:
  IoUringWorkerIntegrationTest() : should_skip_(!isIoUringSupported()) {}

  void SetUp() override {
    if (should_skip_) {
      GTEST_SKIP();
    }
  }

  void initialize() {
    api_ = Api::createApiForTest(time_system_);
    dispatcher_ = api_->allocateDispatcher("test_thread");
    io_uring_worker_ = std::make_unique<IoUringWorkerTestImpl>(
        std::make_unique<IoUringImpl>(20, false, false, 0), *dispatcher_);
  }

  void initializeMultishot() {
    api_ = Api::createApiForTest(time_system_);
    dispatcher_ = api_->allocateDispatcher("test_thread");
    io_uring_worker_ = std::make_unique<IoUringWorkerTestImpl>(
        std::make_unique<IoUringImpl>(20, false, true, 65536), *dispatcher_);
  }

  void createListenerAndConnectedSocketPair() {
    socket(true, true);
    listen();
    connect();
    accept();
  }

  void createListenerAndSocketPair() {
    // Create the client socket as a blocking socket, so we can observe the client socket's behavior
    // on connecting.
    socket(true, false);
    listen();
  }

  void cleanup() {
    Api::OsSysCallsSingleton::get().close(client_socket_);
    Api::OsSysCallsSingleton::get().close(server_socket_);
    Api::OsSysCallsSingleton::get().close(listen_socket_);
  }

  struct sockaddr_in getListenSocketAddress() {
    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    EXPECT_EQ(getsockname(listen_socket_, reinterpret_cast<struct sockaddr*>(&sin), &len), 0);
    return sin;
  }

  void socket(bool nonblock_listen, bool nonblock_client) {
    listen_socket_ =
        Api::OsSysCallsSingleton::get()
            .socket(AF_INET, SOCK_STREAM | (nonblock_listen ? SOCK_NONBLOCK : 0), IPPROTO_TCP)
            .return_value_;
    EXPECT_TRUE(SOCKET_VALID(listen_socket_));

    client_socket_ =
        Api::OsSysCallsSingleton::get()
            .socket(AF_INET, SOCK_STREAM | (nonblock_client ? SOCK_NONBLOCK : 0), IPPROTO_TCP)
            .return_value_;
    EXPECT_TRUE(SOCKET_VALID(client_socket_));
  }
  void listen() {
    struct sockaddr_in listen_addr;
    memset(&listen_addr, 0, sizeof(listen_addr));
    listen_addr.sin_family = AF_INET;
    listen_addr.sin_port = 0;
    EXPECT_EQ(inet_pton(AF_INET, "127.0.0.1", &listen_addr.sin_addr.s_addr), 1);
    EXPECT_EQ(Api::OsSysCallsSingleton::get()
                  .bind(listen_socket_, reinterpret_cast<struct sockaddr*>(&listen_addr),
                        sizeof(listen_addr))
                  .return_value_,
              0);
    EXPECT_EQ(Api::OsSysCallsSingleton::get().listen(listen_socket_, 5).return_value_, 0);
  }
  void connect() {
    struct sockaddr_in listen_addr = getListenSocketAddress();
    Api::OsSysCallsSingleton::get().connect(
        client_socket_, reinterpret_cast<struct sockaddr*>(&listen_addr), sizeof(listen_addr));
    EXPECT_EQ(errno, EINPROGRESS);
  }
  void accept() {
    auto file_event = dispatcher_->createFileEvent(
        listen_socket_,
        [this](uint32_t events) {
          EXPECT_EQ(events, Event::FileReadyType::Read);
          struct sockaddr_in server_addr;
          socklen_t server_addr_len = sizeof(server_addr);
          server_socket_ =
              Api::OsSysCallsSingleton::get()
                  .accept(listen_socket_, reinterpret_cast<struct sockaddr*>(&server_addr),
                          &server_addr_len)
                  .return_value_;
          EXPECT_TRUE(SOCKET_VALID(server_socket_));
          // The server socket should block.
          int flags = fcntl(server_socket_, F_GETFL);
          fcntl(server_socket_, F_SETFL, flags & ~O_NONBLOCK);
          return absl::OkStatus();
        },
        Event::PlatformDefaultTriggerType, Event::FileReadyType::Read);
    while (!SOCKET_VALID(server_socket_)) {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    file_event.reset();
  }

  void runToClose(os_fd_t fd) {
    do {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    } while (fcntl(fd, F_GETFD) == 0);
  }

  const bool should_skip_{false};
  os_fd_t listen_socket_{INVALID_SOCKET};
  os_fd_t server_socket_{INVALID_SOCKET};
  os_fd_t client_socket_{INVALID_SOCKET};
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  Event::GlobalTimeSystem time_system_;
  std::unique_ptr<IoUringWorkerTestImpl> io_uring_worker_;
};

class IoUringReceiveBackpressureIntegrationTest : public IoUringWorkerIntegrationTest,
                                                  public testing::WithParamInterface<bool> {
public:
  void SetUp() override {
    IoUringWorkerIntegrationTest::SetUp();
    if (should_skip_) {
      return;
    }
    api_ = Api::createApiForTest(time_system_);
    dispatcher_ = api_->allocateDispatcher("receive_backpressure");
    io_uring_worker_ = std::make_unique<IoUringWorkerTestImpl>(
        std::make_unique<IoUringImpl>(512, false, GetParam(), 64), *dispatcher_);
    if (GetParam() && !io_uring_worker_->isMultishotEnabled()) {
      GTEST_SKIP() << "Kernel lacks provided buffer rings";
    }
    createListenerAndConnectedSocketPair();
    socket_ = &io_uring_worker_->addBackpressureSocket(server_socket_, [this](uint32_t events) {
      if (events & Event::FileReadyType::Closed) {
        ++close_events_;
      }
      if (events & Event::FileReadyType::Read) {
        const ReadParam& param = socket_->getReadParam().ref();
        if (param.result_ == 0) {
          ++eof_events_;
        } else {
          EXPECT_GT(param.result_, 0);
          const uint64_t count = std::min(max_read_bytes_, param.buf_.length());
          received_.append(param.buf_.toString(), 0, count);
          param.buf_.drain(count);
        }
      }
      return absl::OkStatus();
    });
    socket_->enableRead();
  }

  void TearDown() override {
    io_uring_worker_.reset();
    server_socket_ = INVALID_SOCKET;
    cleanup();
  }

  bool pumpUntil(const std::function<bool()>& condition) {
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    while (!condition()) {
      if (!bound.withinBound()) {
        return false;
      }
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    return true;
  }

  bool finArrived() {
    pollfd descriptor{server_socket_, POLLRDHUP, 0};
    return poll(&descriptor, 1, 0) == 1 && (descriptor.revents & POLLRDHUP) != 0;
  }

  IoUringBackpressureTestSocket* socket_{nullptr};
  std::string received_;
  uint64_t max_read_bytes_{65536};
  unsigned eof_events_{0};
  unsigned close_events_{0};
};

TEST_P(IoUringReceiveBackpressureIntegrationTest, PausedPayloadAndHalfCloseDrainAfterResume) {
  ASSERT_EQ(6, send(client_socket_, "before", 6, MSG_NOSIGNAL));
  ASSERT_TRUE(pumpUntil([this] { return received_ == "before"; }));
  socket_->disableRead();
  ASSERT_EQ(5, send(client_socket_, "after", 5, MSG_NOSIGNAL));
  ASSERT_TRUE(pumpUntil([this] { return socket_->receiveStopped(); }));
  // The in-flight read finished. Further bytes must stay in the kernel until resume.
  EXPECT_EQ("after", socket_->getReadBuffer().toString());
  constexpr absl::string_view queued_payload = "queued";
  ASSERT_EQ(queued_payload.size(),
            send(client_socket_, queued_payload.data(), queued_payload.size(), MSG_NOSIGNAL));
  ASSERT_EQ(0, shutdown(client_socket_, SHUT_WR));
  ASSERT_TRUE(pumpUntil([this] { return finArrived(); }));
  int queued_bytes = 0;
  ASSERT_EQ(0, ioctl(server_socket_, FIONREAD, &queued_bytes));
  EXPECT_EQ(queued_payload.size(), queued_bytes);
  EXPECT_EQ("after", socket_->getReadBuffer().toString());
  EXPECT_EQ("before", received_);
  EXPECT_EQ(0, eof_events_);
  max_read_bytes_ = 2;
  socket_->enableRead();
  ASSERT_TRUE(pumpUntil([this] { return eof_events_ != 0; }));
  EXPECT_EQ("beforeafterqueued", received_);
  EXPECT_EQ(1, eof_events_);
  EXPECT_EQ(0, close_events_);
}

TEST_P(IoUringReceiveBackpressureIntegrationTest, PausedPeerCloseNotifiesWithoutReadResume) {
  socket_->disableRead();
  ASSERT_EQ(6, send(client_socket_, "unread", 6, MSG_NOSIGNAL));
  ASSERT_TRUE(pumpUntil([this] { return socket_->receiveStopped(); }));
  // A socket that starts listening for early close after pausing must install the watch.
  socket_->enableCloseEvent(true);
  ASSERT_EQ(0, shutdown(client_socket_, SHUT_WR));
  ASSERT_TRUE(pumpUntil([this] { return close_events_ != 0; }));
  EXPECT_EQ(1, close_events_);
  EXPECT_TRUE(received_.empty());
  EXPECT_EQ(0, eof_events_);
}

TEST_P(IoUringReceiveBackpressureIntegrationTest, PausedReceiveLeavesExcessInKernel) {
  socket_->disableRead();
  // Larger than both the 8 KiB readv buffer and the 32 KiB provided buffer pool.
  const std::string payload(64 * 1024, 'x');
  ASSERT_EQ(payload.size(), send(client_socket_, payload.data(), payload.size(), MSG_NOSIGNAL));
  int queued_bytes = 0;
  ASSERT_TRUE(pumpUntil([this, &payload, &queued_bytes] {
    if (!socket_->receiveStopped() || ioctl(server_socket_, FIONREAD, &queued_bytes) != 0) {
      return false;
    }
    return socket_->getReadBuffer().length() + queued_bytes == payload.size();
  }));
  // The receive stopped within one readv buffer or the provided buffer pool.
  EXPECT_GT(queued_bytes, 0);
  EXPECT_TRUE(received_.empty());

  socket_->enableRead();
  ASSERT_TRUE(pumpUntil([this, &payload] { return received_.size() == payload.size(); }));
  EXPECT_EQ(payload, received_);
}

INSTANTIATE_TEST_SUITE_P(ReceiveModes, IoUringReceiveBackpressureIntegrationTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Multishot" : "Readv";
                         });

class IoUringReceiveTuningIntegrationTest : public IoUringWorkerIntegrationTest,
                                            public testing::WithParamInterface<bool> {
public:
  static constexpr size_t ReceiveBufferSize = 64;

  void SetUp() override {
    IoUringWorkerIntegrationTest::SetUp();
    if (should_skip_) {
      return;
    }
    api_ = Api::createApiForTest(time_system_);
    dispatcher_ = api_->allocateDispatcher("receive_tuning");
    io_uring_worker_ = std::make_unique<IoUringWorkerTestImpl>(
        std::make_unique<IoUringImpl>(512, false, true, ReceiveBufferSize, 128, GetParam()),
        *dispatcher_);
    if (!io_uring_worker_->isMultishotEnabled()) {
      GTEST_SKIP() << "Kernel lacks provided buffer rings";
    }
    createListenerAndConnectedSocketPair();
    socket_ = &io_uring_worker_->addServerSocket(
        server_socket_,
        [this](uint32_t events) {
          if (events & Event::FileReadyType::Closed) {
            ++close_events_;
          }
          if (events & Event::FileReadyType::Read) {
            const ReadParam& param = socket_->getReadParam().ref();
            if (param.result_ == 0) {
              payload_at_eof_ = received_;
              ++eof_events_;
            } else {
              ++read_callbacks_;
              EXPECT_GT(param.result_, 0);
              if (!GetParam()) {
                EXPECT_LE(param.buf_.length(), ReceiveBufferSize);
              }
              received_.append(param.buf_.toString());
              param.buf_.drain(param.buf_.length());
            }
          }
          return absl::OkStatus();
        },
        false);
  }

  void TearDown() override {
    io_uring_worker_.reset();
    if (socket_ != nullptr) {
      server_socket_ = INVALID_SOCKET;
    }
    cleanup();
  }

  bool pumpUntil(const std::function<bool()>& condition) {
    Event::TestTimeSystem::RealTimeBound bound(TestUtility::DefaultTimeout);
    while (!condition()) {
      if (!bound.withinBound()) {
        return false;
      }
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    return true;
  }

  IoUringSocket* socket_{nullptr};
  std::string received_;
  std::string payload_at_eof_;
  unsigned eof_events_{0};
  unsigned close_events_{0};
  size_t read_callbacks_{0};
};

TEST_P(IoUringReceiveTuningIntegrationTest, ReceivesPayloadAcrossMultipleWrites) {
  const std::string first(4096, 'a');
  ASSERT_EQ(static_cast<ssize_t>(first.size()),
            send(client_socket_, first.data(), first.size(), MSG_NOSIGNAL));
  ASSERT_TRUE(pumpUntil([this, &first] { return received_ == first; }));

  const std::string second(2048, 'b');
  ASSERT_EQ(static_cast<ssize_t>(second.size()),
            send(client_socket_, second.data(), second.size(), MSG_NOSIGNAL));
  ASSERT_TRUE(pumpUntil([this, &first, &second] { return received_ == first + second; }));
  EXPECT_GE(read_callbacks_, 2);
  if (!GetParam()) {
    EXPECT_GE(read_callbacks_, (first.size() + second.size()) / ReceiveBufferSize);
  } else {
    EXPECT_LT(read_callbacks_, (first.size() + second.size()) / ReceiveBufferSize);
  }
  EXPECT_EQ(0, eof_events_);
  EXPECT_EQ(0, close_events_);
}

TEST_P(IoUringReceiveTuningIntegrationTest, DeliversPayloadBeforeHalfCloseEof) {
  const std::string payload(4096, 'x');
  ASSERT_EQ(static_cast<ssize_t>(payload.size()),
            send(client_socket_, payload.data(), payload.size(), MSG_NOSIGNAL));
  ASSERT_EQ(0, shutdown(client_socket_, SHUT_WR));
  ASSERT_TRUE(pumpUntil([this] { return eof_events_ != 0; }));
  EXPECT_EQ(payload, received_);
  EXPECT_EQ(payload, payload_at_eof_);
  EXPECT_EQ(1, eof_events_);
  EXPECT_EQ(0, close_events_);
}

INSTANTIATE_TEST_SUITE_P(Batching, IoUringReceiveTuningIntegrationTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Enabled" : "Disabled";
                         });

TEST_F(IoUringWorkerIntegrationTest, WorkerShutdownWithBlockedWrite) {
  initialize();
  createListenerAndConnectedSocketPair();
  const int buffer_size = 4096;
  ASSERT_EQ(setsockopt(server_socket_, SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size)),
            0);
  ASSERT_EQ(setsockopt(client_socket_, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size)),
            0);
  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  Buffer::OwnedImpl data(std::string(1024 * 1024, 'a'));
  socket.write(data);
  socket.shutdown(SHUT_WR);

  // The peer never reads. Destruction must cancel outstanding operations and discard queued data
  // without running the dispatcher's write timeout timer.
  io_uring_worker_.reset();
  EXPECT_EQ(fcntl(server_socket_, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  server_socket_ = INVALID_SOCKET;
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, Injection) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket =
      dynamic_cast<IoUringSocketTestImpl&>(io_uring_worker_->addTestSocket(server_socket_));
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  socket.injectCompletion(Request::RequestType::Accept);
  socket.injectCompletion(Request::RequestType::Cancel);
  socket.injectCompletion(Request::RequestType::Close);
  socket.injectCompletion(Request::RequestType::Connect);
  socket.injectCompletion(Request::RequestType::Read);
  socket.injectCompletion(Request::RequestType::Write);
  socket.injectCompletion(Request::RequestType::Shutdown);

  // Wait for server socket receive injected completion.
  while (socket.accept_result_ == -1 || socket.cancel_result_ == -1 || socket.close_result_ == -1 ||
         socket.connect_result_ == -1 || socket.read_result_ == -1 || socket.write_result_ == -1 ||
         socket.shutdown_result_ == -1) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_TRUE(socket.is_accept_injected_completion_);
  EXPECT_TRUE(socket.is_cancel_injected_completion_);
  EXPECT_TRUE(socket.is_close_injected_completion_);
  EXPECT_TRUE(socket.is_connect_injected_completion_);
  EXPECT_TRUE(socket.is_read_injected_completion_);
  EXPECT_TRUE(socket.is_write_injected_completion_);
  EXPECT_TRUE(socket.is_shutdown_injected_completion_);
  EXPECT_EQ(socket.accept_result_, -EAGAIN);
  EXPECT_EQ(socket.cancel_result_, -EAGAIN);
  EXPECT_EQ(socket.close_result_, -EAGAIN);
  EXPECT_EQ(socket.connect_result_, -EAGAIN);
  EXPECT_EQ(socket.read_result_, -EAGAIN);
  EXPECT_EQ(socket.write_result_, -EAGAIN);
  EXPECT_EQ(socket.shutdown_result_, -EAGAIN);

  socket.cleanupForTest();
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, MergeInjection) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket =
      dynamic_cast<IoUringSocketTestImpl&>(io_uring_worker_->addTestSocket(server_socket_));
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  socket.injectCompletion(Request::RequestType::Read);
  socket.injectCompletion(Request::RequestType::Read);

  // Waiting for the server socket receive the injected completion.
  while (socket.read_result_ == -1) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_TRUE(socket.is_read_injected_completion_);
  EXPECT_EQ(socket.read_result_, -EAGAIN);
  EXPECT_EQ(socket.nr_completion_, 1);

  socket.cleanupForTest();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketRead) {
  initialize();
  createListenerAndConnectedSocketPair();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&socket, &result](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        EXPECT_NE(std::nullopt, socket->getReadParam());
        result = socket->getReadParam()->result_;
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Write data through client socket.
  std::string write_data = "hello world";
  Api::OsSysCallsSingleton::get().write(client_socket_, write_data.data(), write_data.size());

  // Waiting for the server socket receive the data.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  EXPECT_EQ(result.value(), write_data.length());

  socket->close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

// A `multishot` read delivers data in kernel provided buffers and stays armed across reads, so
// multiple writes are received without resubmitting a read request.
TEST_F(IoUringWorkerIntegrationTest, ServerSocketMultishotRead) {
  initializeMultishot();
  if (!io_uring_worker_->isMultishotEnabled()) {
    GTEST_SKIP() << "multishot receive not supported on this kernel";
  }
  createListenerAndConnectedSocketPair();

  std::optional<int32_t> result = std::nullopt;
  std::string read_data;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&socket, &result, &read_data](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        EXPECT_NE(std::nullopt, socket->getReadParam());
        result = socket->getReadParam()->result_;
        read_data += socket->getReadParam()->buf_.toString();
        socket->getReadParam()->buf_.drain(socket->getReadParam()->buf_.length());
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // The first write is delivered through a provided buffer.
  std::string write_data = "hello world";
  Api::OsSysCallsSingleton::get().write(client_socket_, write_data.data(), write_data.size());
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  EXPECT_EQ(result.value(), write_data.length());
  EXPECT_EQ(read_data, write_data);

  // The read stays armed, so a second write is delivered without resubmitting a read request.
  result = std::nullopt;
  std::string second_write = "second chunk";
  Api::OsSysCallsSingleton::get().write(client_socket_, second_write.data(), second_write.size());
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  EXPECT_EQ(read_data, write_data + second_write);

  socket->close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketReadError) {
  initialize();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      -1,
      [&socket, &result](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        EXPECT_NE(std::nullopt, socket->getReadParam());
        result = socket->getReadParam()->result_;
        socket->close(false);
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Waiting for the server socket receive the data.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_EQ(result.value(), -EBADF);

  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketRemoteClose) {
  initialize();
  createListenerAndConnectedSocketPair();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&socket, &result](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        EXPECT_NE(std::nullopt, socket->getReadParam());
        result = socket->getReadParam()->result_;
        socket->close(false);
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Close the client socket to trigger an error.
  Api::OsSysCallsSingleton::get().close(client_socket_);

  // Waiting for the server socket receive the data.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_EQ(result.value(), 0);

  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

// Verify that enables a socket will continue reading its remaining data.
TEST_F(IoUringWorkerIntegrationTest, ServerSocketDisable) {
  initialize();
  createListenerAndConnectedSocketPair();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  bool drained = false;
  socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&socket, &result, &drained](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        EXPECT_NE(std::nullopt, socket->getReadParam());
        result = socket->getReadParam()->result_;
        if (!drained) {
          socket->getReadParam()->buf_.drain(5);
          drained = true;
        }
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Write data through client socket.
  std::string write_data = "hello world";
  Api::OsSysCallsSingleton::get().write(client_socket_, write_data.data(), write_data.size());

  // Waiting for the server socket receive the data.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_EQ(result.value(), write_data.length());

  // Emulate enable behavior.
  result.reset();
  socket->disableRead();
  socket->enableRead();
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_EQ(result.value(), write_data.length() - 5);

  socket->close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketWrite) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Waiting for the server socket sending the data.
  std::string write_data = "hello world";
  struct Buffer::RawSlice slice;
  slice.mem_ = write_data.data();
  slice.len_ = write_data.length();
  socket.write(&slice, 1);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Read data from client socket.
  struct iovec read_iov;
  auto read_buf = std::make_unique<uint8_t[]>(20);
  read_iov.iov_base = read_buf.get();
  read_iov.iov_len = 20;
  auto size = Api::OsSysCallsSingleton::get().readv(client_socket_, &read_iov, 1).return_value_;
  EXPECT_EQ(write_data.size(), size);

  // Test another write interface.
  Buffer::OwnedImpl buffer;
  buffer.add(write_data);
  socket.write(buffer);
  EXPECT_EQ(buffer.length(), 0);

  size = Api::OsSysCallsSingleton::get().readv(client_socket_, &read_iov, 1).return_value_;
  EXPECT_EQ(write_data.size(), size);

  socket.close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketWriteError) {
  initialize();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      -1,
      [&socket, &result](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Write);
        EXPECT_NE(std::nullopt, socket->getWriteParam());
        result = socket->getWriteParam()->result_;
        socket->close(false);
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);
  socket->disableRead();
  // Waiting for the server socket sending the data.
  std::string write_data = "hello world";
  struct Buffer::RawSlice slice;
  slice.mem_ = write_data.data();
  slice.len_ = write_data.length();
  socket->write(&slice, 1);

  // Waiting for the server socket receive the data.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  EXPECT_EQ(result.value(), -EBADF);

  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketWriteTimeout) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Fill peer socket receive buffer.
  std::string write_data(10000000, 'a');
  struct Buffer::RawSlice slice;
  slice.mem_ = write_data.data();
  slice.len_ = write_data.length();
  // The following line may partially complete since write buffer is full.
  socket.write(&slice, 1);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  // The following will block in iouring.
  socket.write(&slice, 1);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Continuously sending the data in server socket until timeout.
  socket.close(false);
  runToClose(server_socket_);

  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketShutdownAfterWrite) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Waiting for the server socket sending the data.
  std::string write_data = "hello world";
  struct Buffer::RawSlice slice;
  slice.mem_ = write_data.data();
  slice.len_ = write_data.length();
  socket.write(&slice, 1);
  socket.shutdown(SHUT_WR);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Read data from client socket.
  struct iovec read_iov;
  auto read_buf = std::make_unique<uint8_t[]>(20);
  read_iov.iov_base = read_buf.get();
  read_iov.iov_len = 20;
  auto size = Api::OsSysCallsSingleton::get().readv(client_socket_, &read_iov, 1).return_value_;
  EXPECT_EQ(write_data.size(), size);

  socket.close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketCloseAfterShutdown) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  socket.shutdown(SHUT_WR);

  socket.close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketCloseAfterShutdownWrite) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Waiting for the server socket sending the data.
  std::string write_data = "hello world";
  struct Buffer::RawSlice slice;
  slice.mem_ = write_data.data();
  slice.len_ = write_data.length();
  socket.write(&slice, 1);
  socket.shutdown(SHUT_WR);
  socket.close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);

  // Read data from client socket.
  struct iovec read_iov;
  auto read_buf = std::make_unique<uint8_t[]>(20);
  read_iov.iov_base = read_buf.get();
  read_iov.iov_len = 20;
  auto size = Api::OsSysCallsSingleton::get().readv(client_socket_, &read_iov, 1).return_value_;
  EXPECT_EQ(write_data.size(), size);

  size = Api::OsSysCallsSingleton::get().readv(client_socket_, &read_iov, 1).return_value_;
  EXPECT_EQ(0, size);

  cleanup();
}

// This tests the case when the socket disabled, then a remote close happened.
// In this case, we should deliver this close event if the enable_close_event is true.
TEST_F(IoUringWorkerIntegrationTest, ServerSocketCloseAfterDisabledWithEnableCloseEvent) {
  initialize();
  createListenerAndConnectedSocketPair();

  bool is_closed = false;
  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&is_closed](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Closed);
        is_closed = true;
        return absl::OkStatus();
      },
      false);
  socket.enableCloseEvent(true);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);
  // Waiting for the server socket sending the data.
  socket.disableRead();

  Api::OsSysCallsSingleton::get().close(client_socket_);

  while (!is_closed) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  cleanup();
}

// This tests the case when the socket disabled, then a remote close happened.
// Different from the previous cast, in the test the client socket will first write and then
// close.
TEST_F(IoUringWorkerIntegrationTest, ServerSocketReadAndCloseAfterDisabledWithEnableCloseEvent) {
  initialize();
  createListenerAndConnectedSocketPair();

  bool is_closed = false;
  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&is_closed](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Closed);
        is_closed = true;
        return absl::OkStatus();
      },
      true);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);
  // Waiting for the server socket sending the data.
  socket.disableRead();

  // Write data through client socket.
  std::string write_data = "hello world";
  Api::OsSysCallsSingleton::get().write(client_socket_, write_data.data(), write_data.size());
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  Api::OsSysCallsSingleton::get().close(client_socket_);

  while (!is_closed) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  cleanup();
}

// This tests the case when the socket disabled, then a remote close happened.
// In this case, we should deliver this remote close by read event if enable_close_event
// is false.
TEST_F(IoUringWorkerIntegrationTest, ServerSocketCloseWithoutEnableCloseEvent) {
  initialize();
  createListenerAndConnectedSocketPair();

  bool is_closed = false;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&socket, &is_closed](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        EXPECT_NE(socket->getReadParam(), std::nullopt);
        EXPECT_EQ(socket->getReadParam()->result_, 0);
        is_closed = true;
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  Api::OsSysCallsSingleton::get().close(client_socket_);

  while (!is_closed) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketCloseWithAnyRequest) {
  initialize();
  createListenerAndConnectedSocketPair();

  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Disable the socket, then it won't submit any new request.
  socket.disableRead();
  // Write data through client socket, then it will consume the existing request.
  std::string write_data = "hello world";
  Api::OsSysCallsSingleton::get().write(client_socket_, write_data.data(), write_data.size());

  // Running the event loop, to let the iouring worker process the read request.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Close the socket now, it expected the socket will be close directly without cancel.
  socket.close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

// This test ensures that a write after the client reset the connection
// will trigger a closed event.
TEST_F(IoUringWorkerIntegrationTest, ServerSocketWriteWithClientRst) {
  initialize();
  createListenerAndConnectedSocketPair();
  bool expected_read = false;
  bool expected_closed = false;
  auto& socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [&expected_read, &expected_closed](uint32_t events) {
        if (expected_read) {
          EXPECT_TRUE(events | Event::FileReadyType::Read);
          expected_read = false;
          return absl::OkStatus();
        }
        if (expected_closed) {
          EXPECT_TRUE(events | Event::FileReadyType::Closed);
          expected_closed = false;
          return absl::OkStatus();
        }
        // It shouldn't reach here.
        EXPECT_TRUE(false);
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  Api::OsSysCallsSingleton::get().shutdown(client_socket_, SHUT_WR);
  expected_read = true;
  // Running the event loop, to let the iouring worker process the read request.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(expected_read);

  struct linger sl;
  sl.l_onoff = 1;  /* non-zero value enables linger option in kernel */
  sl.l_linger = 0; /* timeout interval in seconds */
  setsockopt(client_socket_, SOL_SOCKET, SO_LINGER, &sl, sizeof(sl));
  Api::OsSysCallsSingleton::get().close(client_socket_);

  expected_closed = true;
  std::string write_data = "hello";
  Buffer::OwnedImpl buffer;
  buffer.add(write_data);
  socket.write(buffer);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(expected_closed);

  // Close the socket now, it expected the socket will be close directly without cancel.
  socket.close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, AddServerSocketWithBuffer) {
  initialize();
  createListenerAndConnectedSocketPair();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  std::string data = "hello";
  Buffer::OwnedImpl buffer;
  buffer.add(data);
  socket = io_uring_worker_->addServerSocket(
      server_socket_, buffer,
      [&socket, &result](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Read);
        EXPECT_NE(std::nullopt, socket->getReadParam());
        result = socket->getReadParam()->result_;
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Waiting for the server socket receive the data.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  EXPECT_EQ(result.value(), data.length());

  socket->close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketCloseButKeepFdOpen) {
  initialize();
  createListenerAndConnectedSocketPair();

  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      server_socket_, [](uint32_t) { return absl::OkStatus(); }, false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  socket->close(true);
  while (!io_uring_worker_->getSockets().empty()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  // Ensure the server socket is still open.
  std::string write_data = "hello world";
  auto rc =
      Api::OsSysCallsSingleton::get().write(server_socket_, write_data.data(), write_data.size());
  EXPECT_EQ(rc.return_value_, write_data.length());

  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ServerSocketUpdateFileEventCb) {
  initialize();
  createListenerAndConnectedSocketPair();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addServerSocket(
      server_socket_,
      [](uint32_t) {
        EXPECT_TRUE(false);
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  socket->setFileReadyCb([&socket, &result](uint32_t events) {
    ASSERT(events == Event::FileReadyType::Read);
    EXPECT_NE(std::nullopt, socket->getReadParam());
    result = socket->getReadParam()->result_;
    return absl::OkStatus();
  });
  // Write data through client socket.
  std::string write_data = "hello world";
  Api::OsSysCallsSingleton::get().write(client_socket_, write_data.data(), write_data.size());

  // Waiting for the server socket receive the data.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  EXPECT_EQ(result.value(), write_data.length());

  socket->close(false);
  runToClose(server_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ClientSocketConnect) {
  initialize();
  createListenerAndSocketPair();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addClientSocket(
      client_socket_,
      [&socket, &result](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Write);
        EXPECT_NE(std::nullopt, socket->getWriteParam());
        result = socket->getWriteParam()->result_;
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Waiting for the client socket connect.
  struct sockaddr_in listen_addr = getListenSocketAddress();
  auto addr = std::make_shared<Network::Address::Ipv4Instance>(&listen_addr);
  socket->connect(addr);

  // Accept through client socket.
  accept();

  // The client socket should be writable.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  EXPECT_EQ(result.value(), 0);

  socket->close(false);
  runToClose(client_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

TEST_F(IoUringWorkerIntegrationTest, ClientSocketConnectError) {
  initialize();
  createListenerAndSocketPair();

  std::optional<int32_t> result = std::nullopt;
  OptRef<IoUringSocket> socket;
  socket = io_uring_worker_->addClientSocket(
      client_socket_,
      [&socket, &result](uint32_t events) {
        ASSERT(events == Event::FileReadyType::Write);
        EXPECT_NE(std::nullopt, socket->getWriteParam());
        result = socket->getWriteParam()->result_;
        return absl::OkStatus();
      },
      false);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 1);

  // Waiting for the client socket connect.
  auto addr = std::make_shared<Network::Address::Ipv4Instance>(0);
  socket->connect(addr);

  // The client socket should be writable.
  while (!result.has_value()) {
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
  EXPECT_EQ(result.value(), -ECONNREFUSED);

  socket->close(false);
  runToClose(client_socket_);
  EXPECT_EQ(io_uring_worker_->getSockets().size(), 0);
  cleanup();
}

} // namespace
} // namespace Io
} // namespace Envoy
