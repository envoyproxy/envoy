#include <memory>
#include <set>
#include <string>
#include <vector>

#include "envoy/http/async_client.h"
#include "envoy/http/header_map.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/http/muxdemux.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "ocpdiag/core/testing/status_matchers.h"

namespace Envoy {
namespace Http {
namespace {

using Server::Configuration::MockFactoryContext;
using StatusHelpers::StatusIs;
using ::testing::NiceMock;

class HttpMuxDemuxTest : public testing::Test {
public:
  RequestHeaderMapPtr makeRequestHeaders() {
    return RequestHeaderMapPtr{
        new TestRequestHeaderMapImpl{{":method", "POST"}, {"host", "host"}, {"path", "/mcp"}}};
  }

  ResponseHeaderMapPtr makeResponseHeaders() {
    return ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}};
  }

  ResponseTrailerMapPtr makeResponseTrailers() {
    return ResponseTrailerMapPtr{new TestResponseTrailerMapImpl{{"foo", "bar"}}};
  }

  std::shared_ptr<MockAsyncClientStreamCallbacks> makeAsyncClientStreamCallbacks() {
    return std::make_shared<NiceMock<MockAsyncClientStreamCallbacks>>();
  }

  void initializeThreadLocalClusters(const std::vector<std::string>& clusters) {
    factory_context_.server_factory_context_.cluster_manager_.initializeThreadLocalClusters(
        clusters);
    EXPECT_CALL(factory_context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                    .async_client_,
                start(_, _))
        .WillRepeatedly([this](Http::AsyncClient::StreamCallbacks& callbacks,
                               const Http::AsyncClient::StreamOptions&) {
          http_callbacks_.push_back(&callbacks);
          http_streams_.emplace_back(std::make_unique<NiceMock<MockAsyncClientStream>>());
          return http_streams_.back().get();
        });
  }

  // Makes reset() of every started stream call onReset() on the stream's callbacks synchronously,
  // as AsyncStreamImpl::reset() does.
  void resetCallsOnReset() {
    for (size_t i = 0; i < http_streams_.size(); ++i) {
      ON_CALL(*http_streams_[i], reset()).WillByDefault([this, i]() {
        if (closed_streams_.insert(i).second) {
          http_callbacks_[i]->onReset();
        }
      });
    }
  }

  // Answers stream `i` from inside a send call the way AsyncStreamImpl delivers a local reply of
  // the router (e.g. 503 "no healthy upstream"): headers, body with end_stream, then onComplete(),
  // unless the stream was reset in the meantime.
  void sendLocalReply(size_t i) {
    http_callbacks_[i]->onHeaders(
        ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "503"}}}, false);
    if (closed_streams_.contains(i)) {
      return;
    }
    Buffer::OwnedImpl body("no healthy upstream");
    http_callbacks_[i]->onData(body, true);
    if (closed_streams_.insert(i).second) {
      http_callbacks_[i]->onComplete();
    }
  }

  // Resets stream `i` from inside a send call, as AsyncStreamImpl does when it fails
  // synchronously (e.g. sendData() while the router is still waiting for a host).
  void failStream(size_t i) {
    if (closed_streams_.insert(i).second) {
      http_callbacks_[i]->onReset();
    }
  }

  absl::StatusOr<std::unique_ptr<MultiStream>> multicastToClusters(
      MuxDemux& multiplexer,
      const std::vector<std::shared_ptr<MockAsyncClientStreamCallbacks>>& callbacks) {
    std::vector<MuxDemux::Callbacks> mux_callbacks;
    for (size_t i = 0; i < callbacks.size(); ++i) {
      mux_callbacks.push_back({
          .cluster_name = absl::StrCat("cluster", i + 1),
          .callbacks = callbacks[i],
          .options = std::nullopt,
      });
    }
    return multiplexer.multicast(AsyncClient::StreamOptions(), mux_callbacks);
  }

  NiceMock<MockFactoryContext> factory_context_;
  std::vector<AsyncClient::StreamCallbacks*> http_callbacks_;
  std::vector<std::unique_ptr<NiceMock<MockAsyncClientStream>>> http_streams_;
  // Streams that were reset or answered completely: AsyncStreamImpl calls nothing on them anymore.
  std::set<size_t> closed_streams_;
};

TEST_F(HttpMuxDemuxTest, MulticastFailsWithoutClusters) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  auto callbacks = makeAsyncClientStreamCallbacks();
  // If no provided clusters exist, multicast call fails.
  EXPECT_THAT(multiplexer->multicast(AsyncClient::StreamOptions(),
                                     {
                                         {
                                             .cluster_name = "cluster1",
                                             .callbacks = callbacks,
                                             .options = std::nullopt,
                                         },
                                         {
                                             .cluster_name = "cluster2",
                                             .callbacks = callbacks,
                                             .options = std::nullopt,
                                         },
                                     }),
              StatusIs(absl::StatusCode::kInternal));
}

TEST_F(HttpMuxDemuxTest, MulticastFailsWithNoStreamsStarted) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  auto callbacks = makeAsyncClientStreamCallbacks();
  // Add clusters. The fake HttpClient does not create streams by default.
  factory_context_.server_factory_context_.cluster_manager_.initializeThreadLocalClusters(
      {"cluster1", "cluster2"});
  EXPECT_THAT(multiplexer->multicast(AsyncClient::StreamOptions(),
                                     {
                                         {
                                             .cluster_name = "cluster1",
                                             .callbacks = callbacks,
                                             .options = std::nullopt,
                                         },
                                         {
                                             .cluster_name = "cluster2",
                                             .callbacks = callbacks,
                                             .options = std::nullopt,
                                         },
                                     }),
              StatusIs(absl::StatusCode::kInternal));
}

TEST_F(HttpMuxDemuxTest, IdleInvariants) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  // Initial state is idle.
  EXPECT_TRUE(multiplexer->isIdle());
  // If multicast call fails, multiplexer remains idle.
  EXPECT_THAT(multiplexer->multicast(AsyncClient::StreamOptions(), {}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_TRUE(multiplexer->isIdle());

  initializeThreadLocalClusters({"cluster"});
  // If multicast call succeeds, multiplexer is not idle.
  auto callbacks = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream, multiplexer->multicast(AsyncClient::StreamOptions(),
                                                                {
                                                                    {
                                                                        .cluster_name = "cluster",
                                                                        .callbacks = callbacks,
                                                                        .options = std::nullopt,
                                                                    },
                                                                }));
  EXPECT_FALSE(multiplexer->isIdle());
  EXPECT_FALSE(multistream->isIdle());

  // Reset the only stream, and multiplexer must switch to idle.
  EXPECT_CALL(*callbacks, onReset());
  http_callbacks_[0]->onReset();
  EXPECT_TRUE(multiplexer->isIdle());
  EXPECT_TRUE(multistream->isIdle());
}

TEST_F(HttpMuxDemuxTest, Multicast) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream, multiplexer->multicast(AsyncClient::StreamOptions(),
                                                                {
                                                                    {
                                                                        .cluster_name = "cluster1",
                                                                        .callbacks = callbacks1,
                                                                        .options = std::nullopt,
                                                                    },
                                                                    {
                                                                        .cluster_name = "cluster2",
                                                                        .callbacks = callbacks2,
                                                                        .options = std::nullopt,
                                                                    },
                                                                }));
  EXPECT_FALSE(multiplexer->isIdle());
  EXPECT_FALSE(multistream->isIdle());

  // Send headers, data and trailers to all streams.
  EXPECT_CALL(*http_streams_[0], sendHeaders(_, false));
  EXPECT_CALL(*http_streams_[1], sendHeaders(_, false));
  auto headers = makeRequestHeaders();
  multistream->multicastHeaders(*headers, false);

  EXPECT_CALL(*http_streams_[0], sendData(_, false)).WillOnce([](Buffer::Instance& data, bool) {
    data.drain(data.length());
  });
  // Make sure draining of the buffer does not affect other sendData calls.
  EXPECT_CALL(*http_streams_[1], sendData(_, false)).WillOnce([](Buffer::Instance& data, bool) {
    EXPECT_EQ(data.toString(), "data");
  });
  auto data = Buffer::OwnedImpl("data");
  multistream->multicastData(data, false);

  auto trailers = RequestTrailerMapPtr{new TestRequestTrailerMapImpl{{"foo", "bar"}}};
  EXPECT_CALL(*http_streams_[0], sendTrailers(_));
  EXPECT_CALL(*http_streams_[1], sendTrailers(_));
  multistream->multicastTrailers(*trailers);

  // Get responses from both streams.
  EXPECT_CALL(*callbacks1, onHeaders_(_, false));
  EXPECT_CALL(*callbacks2, onHeaders_(_, false));
  http_callbacks_[0]->onHeaders(makeResponseHeaders(), false);
  http_callbacks_[1]->onHeaders(makeResponseHeaders(), false);

  EXPECT_CALL(*callbacks1, onData(_, false));
  EXPECT_CALL(*callbacks2, onData(_, false));
  http_callbacks_[0]->onData(data, false);
  http_callbacks_[1]->onData(data, false);

  EXPECT_CALL(*callbacks1, onTrailers_(_));
  EXPECT_CALL(*callbacks2, onTrailers_(_));
  http_callbacks_[0]->onTrailers(makeResponseTrailers());
  http_callbacks_[1]->onTrailers(makeResponseTrailers());

  EXPECT_CALL(*callbacks1, onComplete());
  EXPECT_CALL(*callbacks2, onComplete());
  http_callbacks_[0]->onComplete();
  http_callbacks_[1]->onComplete();

  EXPECT_TRUE(multiplexer->isIdle());
  EXPECT_TRUE(multistream->isIdle());
}

TEST_F(HttpMuxDemuxTest, DeletingMultistreamResetsActiveStareams) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream, multiplexer->multicast(AsyncClient::StreamOptions(),
                                                                {
                                                                    {
                                                                        .cluster_name = "cluster1",
                                                                        .callbacks = callbacks1,
                                                                        .options = std::nullopt,
                                                                    },
                                                                    {
                                                                        .cluster_name = "cluster2",
                                                                        .callbacks = callbacks2,
                                                                        .options = std::nullopt,
                                                                    },
                                                                }));

  EXPECT_CALL(*http_streams_[0], sendHeaders(_, true));
  EXPECT_CALL(*http_streams_[1], sendHeaders(_, true));
  auto headers = makeRequestHeaders();
  multistream->multicastHeaders(*headers, true);

  // Complete stream 2, but leave stream 1 incomplete.
  EXPECT_CALL(*callbacks2, onHeaders_(_, true));
  http_callbacks_[1]->onHeaders(makeResponseHeaders(), true);
  EXPECT_CALL(*callbacks2, onComplete());
  http_callbacks_[1]->onComplete();

  EXPECT_CALL(*http_streams_[0], reset());
  multistream.reset();

  EXPECT_TRUE(multiplexer->isIdle());
}

TEST_F(HttpMuxDemuxTest, MulticastWithPerBackendOptions) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);

  // Track the options passed to start() for each stream
  std::vector<AsyncClient::StreamOptions> captured_options;
  factory_context_.server_factory_context_.cluster_manager_.initializeThreadLocalClusters(
      {"cluster1", "cluster2"});
  EXPECT_CALL(
      factory_context_.server_factory_context_.cluster_manager_.thread_local_cluster_.async_client_,
      start(_, _))
      .WillRepeatedly([this, &captured_options](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions& options) {
        captured_options.push_back(options);
        http_callbacks_.push_back(&callbacks);
        http_streams_.emplace_back(std::make_unique<NiceMock<MockAsyncClientStream>>());
        return http_streams_.back().get();
      });

  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();

  // Create per-backend options with different timeouts
  AsyncClient::StreamOptions options1;
  options1.setTimeout(std::chrono::milliseconds(1000));
  AsyncClient::StreamOptions options2;
  options2.setTimeout(std::chrono::milliseconds(5000));

  ASSERT_OK_AND_ASSIGN(auto multistream, multiplexer->multicast(AsyncClient::StreamOptions(),
                                                                {
                                                                    {
                                                                        .cluster_name = "cluster1",
                                                                        .callbacks = callbacks1,
                                                                        .options = options1,
                                                                    },
                                                                    {
                                                                        .cluster_name = "cluster2",
                                                                        .callbacks = callbacks2,
                                                                        .options = options2,
                                                                    },
                                                                }));

  // Verify that per-backend options were used
  ASSERT_EQ(captured_options.size(), 2);
  EXPECT_EQ(captured_options[0].timeout, std::chrono::milliseconds(1000));
  EXPECT_EQ(captured_options[1].timeout, std::chrono::milliseconds(5000));

  // Complete the streams to clean up
  EXPECT_CALL(*callbacks1, onReset());
  EXPECT_CALL(*callbacks2, onReset());
  http_callbacks_[0]->onReset();
  http_callbacks_[1]->onReset();
}

TEST_F(HttpMuxDemuxTest, MulticastDifferentHeaders) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream, multiplexer->multicast(AsyncClient::StreamOptions(),
                                                                {
                                                                    {
                                                                        .cluster_name = "cluster1",
                                                                        .callbacks = callbacks1,
                                                                        .options = std::nullopt,
                                                                    },
                                                                    {
                                                                        .cluster_name = "cluster2",
                                                                        .callbacks = callbacks2,
                                                                        .options = std::nullopt,
                                                                    },
                                                                }));

  // Send different headers and data.
  EXPECT_CALL(*http_streams_[0], sendHeaders(_, false));
  EXPECT_CALL(*http_streams_[1], sendHeaders(_, false));
  for (auto stream : *multistream) {
    auto headers = makeRequestHeaders();
    stream->sendHeaders(*headers, false);
  }

  EXPECT_CALL(*http_streams_[0], sendData(_, true));
  EXPECT_CALL(*http_streams_[1], sendData(_, true));
  for (auto stream : *multistream) {
    auto data = Buffer::OwnedImpl("data");
    stream->sendData(data, true);
  }

  // Get responses from both streams.
  EXPECT_CALL(*callbacks1, onHeaders_(_, false));
  EXPECT_CALL(*callbacks2, onHeaders_(_, false));
  http_callbacks_[0]->onHeaders(makeResponseHeaders(), false);
  http_callbacks_[1]->onHeaders(makeResponseHeaders(), false);

  EXPECT_CALL(*callbacks1, onData(_, true));
  EXPECT_CALL(*callbacks2, onData(_, true));
  auto data = Buffer::OwnedImpl("data");
  http_callbacks_[0]->onData(data, true);
  http_callbacks_[1]->onData(data, true);

  EXPECT_CALL(*callbacks1, onComplete());
  EXPECT_CALL(*callbacks2, onComplete());
  http_callbacks_[0]->onComplete();
  http_callbacks_[1]->onComplete();

  EXPECT_TRUE(multiplexer->isIdle());
  EXPECT_TRUE(multistream->isIdle());
}

// The owner of a MultiStream may release it from a stream callback, e.g. once it has the response
// it needs. Releasing it resets the streams that are still open, and must leave the multiplexer
// idle.
TEST_F(HttpMuxDemuxTest, ReleaseMultistreamInOnComplete) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*callbacks1, onHeaders_(_, true));
  http_callbacks_[0]->onHeaders(makeResponseHeaders(), true);

  // Stream 1 completes and its owner releases the MultiStream. Stream 2 is still open.
  EXPECT_CALL(*callbacks1, onComplete()).WillOnce([&multistream]() { multistream.reset(); });
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  closed_streams_.insert(0);
  http_callbacks_[0]->onComplete();

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

TEST_F(HttpMuxDemuxTest, ReleaseMultistreamInOnReset) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*callbacks1, onHeaders_(_, false));
  http_callbacks_[0]->onHeaders(makeResponseHeaders(), false);

  // Stream 1 is reset (e.g. its upstream connection closed after the response headers) and its
  // owner releases the MultiStream. Stream 2 is still open.
  EXPECT_CALL(*callbacks1, onReset()).WillOnce([&multistream]() { multistream.reset(); });
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  closed_streams_.insert(0);
  http_callbacks_[0]->onReset();

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

// A stream may fail synchronously inside a send call. If its owner releases the MultiStream then,
// the multicast must stop: the remaining streams have been reset and must not be sent to.
TEST_F(HttpMuxDemuxTest, ReleaseMultistreamDuringMulticastHeaders) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*http_streams_[0], sendHeaders(_, false)).WillOnce([this](RequestHeaderMap&, bool) {
    failStream(0);
  });
  EXPECT_CALL(*callbacks1, onReset()).WillOnce([&multistream]() { multistream.reset(); });
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  EXPECT_CALL(*http_streams_[1], sendHeaders(_, _)).Times(0);
  auto headers = makeRequestHeaders();
  multistream->multicastHeaders(*headers, false);

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

// As above, but stream 1 is answered with a local reply inside sendHeaders() and its owner releases
// the MultiStream when the reply ends, before the stream completes.
TEST_F(HttpMuxDemuxTest, ReleaseMultistreamOnLocalReplyDuringMulticastHeaders) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*http_streams_[0], sendHeaders(_, false)).WillOnce([this](RequestHeaderMap&, bool) {
    sendLocalReply(0);
  });
  EXPECT_CALL(*callbacks1, onData(_, true)).WillOnce([&multistream](Buffer::Instance&, bool) {
    multistream.reset();
  });
  EXPECT_CALL(*http_streams_[0], reset());
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  EXPECT_CALL(*http_streams_[1], sendHeaders(_, _)).Times(0);
  auto headers = makeRequestHeaders();
  multistream->multicastHeaders(*headers, false);

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

TEST_F(HttpMuxDemuxTest, ReleaseMultistreamDuringMulticastData) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*http_streams_[0], sendData(_, true)).WillOnce([this](Buffer::Instance&, bool) {
    failStream(0);
  });
  EXPECT_CALL(*callbacks1, onReset()).WillOnce([&multistream]() { multistream.reset(); });
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  EXPECT_CALL(*http_streams_[1], sendData(_, _)).Times(0);
  Buffer::OwnedImpl data("data");
  multistream->multicastData(data, true);

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

TEST_F(HttpMuxDemuxTest, ReleaseMultistreamOnLocalReplyDuringMulticastData) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*http_streams_[0], sendData(_, true)).WillOnce([this](Buffer::Instance& data, bool) {
    data.drain(data.length());
    sendLocalReply(0);
  });
  EXPECT_CALL(*callbacks1, onData(_, true)).WillOnce([&multistream](Buffer::Instance&, bool) {
    multistream.reset();
  });
  EXPECT_CALL(*http_streams_[0], reset());
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  EXPECT_CALL(*http_streams_[1], sendData(_, _)).Times(0);
  Buffer::OwnedImpl data("data");
  multistream->multicastData(data, true);

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

TEST_F(HttpMuxDemuxTest, ReleaseMultistreamOnLocalReplyDuringMulticastTrailers) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*http_streams_[0], sendTrailers(_)).WillOnce([this](RequestTrailerMap&) {
    sendLocalReply(0);
  });
  EXPECT_CALL(*callbacks1, onData(_, true)).WillOnce([&multistream](Buffer::Instance&, bool) {
    multistream.reset();
  });
  EXPECT_CALL(*http_streams_[0], reset());
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  EXPECT_CALL(*http_streams_[1], sendTrailers(_)).Times(0);
  auto trailers = RequestTrailerMapPtr{new TestRequestTrailerMapImpl{{"foo", "bar"}}};
  multistream->multicastTrailers(*trailers);

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

// multicastReset() resets each stream, and AsyncStreamImpl::reset() calls onReset() synchronously.
// The owner may release the MultiStream from that callback.
TEST_F(HttpMuxDemuxTest, ReleaseMultistreamDuringMulticastReset) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2}));
  resetCallsOnReset();

  EXPECT_CALL(*http_streams_[0], reset());
  EXPECT_CALL(*callbacks1, onReset()).WillOnce([&multistream]() { multistream.reset(); });
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*callbacks2, onReset());
  multistream->multicastReset();

  EXPECT_EQ(nullptr, multistream);
  EXPECT_TRUE(multiplexer->isIdle());
}

// A stream may consume the data and complete synchronously inside sendData(). Every other stream
// must still receive the whole data.
TEST_F(HttpMuxDemuxTest, MulticastDataAfterSynchronousCompletion) {
  auto multiplexer = MuxDemux::create(factory_context_.server_factory_context_);
  initializeThreadLocalClusters({"cluster1", "cluster2", "cluster3"});
  auto callbacks1 = makeAsyncClientStreamCallbacks();
  auto callbacks2 = makeAsyncClientStreamCallbacks();
  auto callbacks3 = makeAsyncClientStreamCallbacks();
  ASSERT_OK_AND_ASSIGN(auto multistream,
                       multicastToClusters(*multiplexer, {callbacks1, callbacks2, callbacks3}));
  resetCallsOnReset();

  // Like AsyncStreamImpl, every stream moves the slices out of the buffer it is given.
  EXPECT_CALL(*http_streams_[0], sendData(_, true)).WillOnce([this](Buffer::Instance& data, bool) {
    EXPECT_EQ("data", data.toString());
    data.drain(data.length());
    sendLocalReply(0);
  });
  EXPECT_CALL(*callbacks1, onComplete());
  EXPECT_CALL(*http_streams_[1], sendData(_, true)).WillOnce([](Buffer::Instance& data, bool) {
    EXPECT_EQ("data", data.toString());
    data.drain(data.length());
  });
  EXPECT_CALL(*http_streams_[2], sendData(_, true)).WillOnce([](Buffer::Instance& data, bool) {
    EXPECT_EQ("data", data.toString());
    data.drain(data.length());
  });
  Buffer::OwnedImpl data("data");
  multistream->multicastData(data, true);

  EXPECT_FALSE(multiplexer->isIdle());
  EXPECT_CALL(*http_streams_[0], reset()).Times(0);
  EXPECT_CALL(*http_streams_[1], reset());
  EXPECT_CALL(*http_streams_[2], reset());
}

} // namespace
} // namespace Http
} // namespace Envoy
