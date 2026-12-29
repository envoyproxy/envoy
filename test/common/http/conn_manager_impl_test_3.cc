#include <chrono>
#include <tuple>

#include "test/common/http/conn_manager_impl_test_base.h"
#include "test/common/http/custom_header_extension.h"
#include "test/extensions/filters/network/common/fuzz/utils/fakes.h"
#include "test/server/utility.h"
#include "test/test_common/test_runtime.h"

namespace Envoy {
namespace Http {

using testing::AtLeast;
using testing::InSequence;
using ::testing::Mock;
using testing::Return;
using testing::ReturnArg;
using testing::ReturnRef;

// Filter stops headers iteration without ending the stream, then injects a body later.
TEST_F(HttpConnectionManagerImplTest, FilterStopIterationInjectBody) {
  setup();
  setupFilterChain(2, 2);

  // Decode filter 0 changes end_stream to false.
  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  // Kick off the incoming data.
  startRequest(true);

  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  // Decode filter 0 injects request body later.
  Buffer::OwnedImpl data("hello");
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(data, true);

  // Encode filter 1 changes end_stream to false.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), true, "details");

  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  // Encode filter 1 injects request body later.
  Buffer::OwnedImpl data2("hello");
  encoder_filters_[1]->callbacks_->injectEncodedDataToFilterChain(data2, true);
}

// Filter stops headers iteration, then injects headers later.
TEST_F(HttpConnectionManagerImplTest, FilterStopIterationInjectHeaders) {
  setup();
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  // Kick off the incoming request.
  startRequest(false);

  // Filter 0 now injects headers to the rest of the filter chain.
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  decoder_filters_[0]->callbacks_->injectDecodedHeadersToFilterChain(false);

  // Subsequent data is processed normally.
  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  Buffer::OwnedImpl data("hello");
  decoder_->decodeData(data, true);

  // Clean up stream by sending response.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeHeaders(_, true));
  expectOnDestroy();

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), true, "details");
}

// Filter stops headers iteration for a header-only request, then injects headers with end_stream.
TEST_F(HttpConnectionManagerImplTest, FilterStopIterationInjectHeadersEndStream) {
  setup();
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  startRequest(true);

  // Filter 0 now injects headers with end_stream to the rest of the filter chain.
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  decoder_filters_[0]->callbacks_->injectDecodedHeadersToFilterChain(true);

  // Clean up stream by sending response.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeHeaders(_, true));
  expectOnDestroy();

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), true, "details");
}

// Filter calls injectDecodedHeadersToFilterChain a second time, which should be a no-op.
TEST_F(HttpConnectionManagerImplTest, FilterStopIterationInjectHeadersCalledTwiceNoOp) {
  setup();
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  startRequest(false);

  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .Times(1)
      .WillOnce(Return(FilterHeadersStatus::Continue));

  decoder_filters_[0]->callbacks_->injectDecodedHeadersToFilterChain(false);
  // Second call does not trigger decodeHeaders on decoder_filters_[1] again.
  decoder_filters_[0]->callbacks_->injectDecodedHeadersToFilterChain(false);

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  Buffer::OwnedImpl data("hello");
  decoder_->decodeData(data, true);

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeHeaders(_, true));
  expectOnDestroy();

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), true, "details");
}

// Encoder filter stops headers iteration, then injects encoded headers later.
TEST_F(HttpConnectionManagerImplTest, FilterStopIterationInjectEncodedHeaders) {
  setup();
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  startRequest(true);

  // Encoder filter 1 stops headers iteration.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), false, "details");

  // Encoder filter 1 now injects encoded headers to the rest of the filter chain.
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));

  encoder_filters_[1]->callbacks_->injectEncodedHeadersToFilterChain(false);

  // Subsequent response data is processed normally.
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  Buffer::OwnedImpl data("response body");
  decoder_filters_[1]->callbacks_->encodeData(data, true);
}

// Encoder filter stops headers iteration for a header-only response, then injects headers with
// end_stream.
TEST_F(HttpConnectionManagerImplTest, FilterStopIterationInjectEncodedHeadersEndStream) {
  setup();
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  startRequest(true);

  // Encoder filter 1 stops headers iteration.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), true, "details");

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeHeaders(_, true));
  expectOnDestroy();

  encoder_filters_[1]->callbacks_->injectEncodedHeadersToFilterChain(true);
}

// Encoder filter calls injectEncodedHeadersToFilterChain a second time, which should be a no-op.
TEST_F(HttpConnectionManagerImplTest, FilterStopIterationInjectEncodedHeadersCalledTwiceNoOp) {
  setup();
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  startRequest(true);

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), false, "details");

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .Times(1)
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));

  encoder_filters_[1]->callbacks_->injectEncodedHeadersToFilterChain(false);
  // Second call does not trigger encodeHeaders again.
  encoder_filters_[1]->callbacks_->injectEncodedHeadersToFilterChain(false);

  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  Buffer::OwnedImpl data("response body");
  decoder_filters_[1]->callbacks_->encodeData(data, true);
}

// Tests for a filter that resumes iteration while an earlier filter holds the end of the stream:
// the earlier filter returned StopIterationNoBuffer for the frame that ended the stream and sends
// the body on later, as a filter that streams the body to another service does (e.g. ext_proc in
// STREAMED body mode). The end of the stream is then the earlier filter's to send on.
class HttpConnectionManagerImplHeldEndStreamTest : public HttpConnectionManagerImplTest {
public:
  // Sends a header-only request through all the decoder filters.
  void sendHeaderOnlyRequest() {
    for (auto* filter : decoder_filters_) {
      EXPECT_CALL(*filter, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(*filter, decodeComplete());
    }
    startRequest(true);
  }

  // Starts a response, without ending it, from the last decoder filter.
  void startResponse() {
    decoder_filters_.back()->callbacks_->streamInfo().setResponseCodeDetails("");
    decoder_filters_.back()->callbacks_->encodeHeaders(
        makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), false, "details");
  }

  // Finishes the stream with a header-only response from the last decoder filter.
  void sendHeaderOnlyResponse() {
    for (auto filter = encoder_filters_.rbegin(); filter != encoder_filters_.rend(); filter++) {
      EXPECT_CALL(**filter, encodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(**filter, encodeComplete());
    }
    EXPECT_CALL(response_encoder_, encodeHeaders(_, true));
    expectOnDestroy();

    decoder_filters_.back()->callbacks_->streamInfo().setResponseCodeDetails("");
    decoder_filters_.back()->callbacks_->encodeHeaders(
        makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), true, "details");
  }

  // The first decoder filter sends the request headers on and the second one stops them. The
  // whole body then arrives and the first filter returns first_filter_data_status for it.
  void startRequestWithSecondFilterStoppingHeaders(FilterDataStatus first_filter_data_status) {
    EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::StopIteration));
    startRequest(false);

    EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
        .WillOnce(Return(first_filter_data_status));
    EXPECT_CALL(*decoder_filters_[0], decodeComplete());
    Buffer::OwnedImpl data("hello");
    decoder_->decodeData(data, true);
  }

  // The first encoder filter (the last one in the configuration) sends the response headers on
  // and the second one stops them. The whole body then arrives and the first filter returns
  // first_filter_data_status for it.
  void startResponseWithSecondFilterStoppingHeaders(FilterDataStatus first_filter_data_status) {
    sendHeaderOnlyRequest();

    EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::StopIteration));
    startResponse();

    EXPECT_CALL(*encoder_filters_[2], encodeData(_, true))
        .WillOnce(Return(first_filter_data_status));
    EXPECT_CALL(*encoder_filters_[2], encodeComplete());
    Buffer::OwnedImpl data("hello");
    decoder_filters_.back()->callbacks_->encodeData(data, true);
  }

  // A filter that left the frame that ended the stream in the filter manager's buffer does not
  // hold the end of the stream: a later filter that resumes sends the buffered body on, as the end
  // of the stream, as it always did without per-filter buffer. The body is not dropped.
  void testDecodingEndStreamBufferedByEarlierFilter(FilterDataStatus status) {
    setup();
    setupFilterChain(3, 2);
    startRequestWithSecondFilterStoppingHeaders(status);

    EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString("hello"), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*decoder_filters_[2], decodeComplete());
    decoder_filters_[1]->callbacks_->continueDecoding();

    sendHeaderOnlyResponse();
  }

  // Encoder mirror of testDecodingEndStreamBufferedByEarlierFilter().
  void testEncodingEndStreamBufferedByEarlierFilter(FilterDataStatus status) {
    setup();
    setupFilterChain(1, 3);
    startResponseWithSecondFilterStoppingHeaders(status);

    EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
    EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("hello"), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*encoder_filters_[0], encodeComplete());
    EXPECT_CALL(response_encoder_, encodeData(BufferString("hello"), true));
    expectOnDestroy();
    encoder_filters_[1]->callbacks_->continueEncoding();
  }
};

// Runs with per-filter buffer disabled and enabled, and with the runtime guard of the fix enabled
// and disabled. With per-filter buffer a resuming filter never ends the stream on behalf of an
// earlier filter, whatever the guard is.
class HttpConnectionManagerImplHeldEndStreamRuntimeTest
    : public HttpConnectionManagerImplHeldEndStreamTest,
      public testing::WithParamInterface<std::tuple<bool, bool>> {
public:
  HttpConnectionManagerImplHeldEndStreamRuntimeTest() {
    const std::string per_filter_buffer = std::get<0>(GetParam()) ? "true" : "false";
    const std::string guard = std::get<1>(GetParam()) ? "true" : "false";
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.filter_manager_per_filter_buffer", per_filter_buffer},
         {"envoy.reloadable_features.filter_manager_continue_without_held_end_stream", guard}});
  }

  // Whether a resuming filter leaves the end of the stream to the earlier filter holding it.
  bool endStreamLeftToHoldingFilter() const {
    return std::get<0>(GetParam()) || std::get<1>(GetParam());
  }

  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(PerFilterBufferAndRuntimeGuard,
                         HttpConnectionManagerImplHeldEndStreamRuntimeTest,
                         testing::Combine(testing::Bool(), testing::Bool()));

// The second filter continues the headers it stopped, once the whole request has been received
// and before the first filter has injected the body it holds. It continues the headers only: the
// body and the end of the stream are the first filter's to send on. Before the fix, without
// per-filter buffer, the second filter ended the stream with an empty body.
TEST_P(HttpConnectionManagerImplHeldEndStreamRuntimeTest, ContinueDecodingHeaders) {
  setup();
  setupFilterChain(3, 2);
  startRequestWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  if (endStreamLeftToHoldingFilter()) {
    EXPECT_CALL(*decoder_filters_[2], decodeData(_, _)).Times(0);
    EXPECT_CALL(*decoder_filters_[2], decodeComplete()).Times(0);
  } else {
    EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString(""), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  }
  decoder_filters_[1]->callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[2]);

  if (endStreamLeftToHoldingFilter()) {
    // The first filter injects the body, which ends the stream.
    EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("hello"), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*decoder_filters_[1], decodeComplete());
    EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString("hello"), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*decoder_filters_[2], decodeComplete());
    Buffer::OwnedImpl injected("hello");
    decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(injected, true);
  }

  sendHeaderOnlyResponse();
}

// Encoder mirror of ContinueDecodingHeaders.
TEST_P(HttpConnectionManagerImplHeldEndStreamRuntimeTest, ContinueEncodingHeaders) {
  setup();
  setupFilterChain(1, 3);
  startResponseWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  if (!endStreamLeftToHoldingFilter()) {
    EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString(""), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*encoder_filters_[0], encodeComplete());
    EXPECT_CALL(response_encoder_, encodeData(BufferString(""), true));
    expectOnDestroy();
    encoder_filters_[1]->callbacks_->continueEncoding();
    return;
  }
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, _)).Times(0);
  EXPECT_CALL(response_encoder_, encodeData(_, _)).Times(0);
  encoder_filters_[1]->callbacks_->continueEncoding();
  testing::Mock::VerifyAndClearExpectations(encoder_filters_[0]);
  testing::Mock::VerifyAndClearExpectations(&response_encoder_);

  // The first filter injects the body, which ends the stream.
  EXPECT_CALL(*encoder_filters_[1], encodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(BufferString("hello"), true));
  expectOnDestroy();
  Buffer::OwnedImpl injected("hello");
  encoder_filters_[2]->callbacks_->injectEncodedDataToFilterChain(injected, true);
}

// The filter holding the end of the stream never resumes iteration and never injects it. The
// stream is then not ended by the later filter that resumes: it stays open, as it does when no
// later filter stops the headers, until something else ends it (here, a response). Before the fix,
// without per-filter buffer, the later filter ended the stream with an empty body.
TEST_P(HttpConnectionManagerImplHeldEndStreamRuntimeTest, HoldingDecoderFilterNeverResumes) {
  setup();
  setupFilterChain(3, 2);
  startRequestWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  if (endStreamLeftToHoldingFilter()) {
    EXPECT_CALL(*decoder_filters_[2], decodeData(_, _)).Times(0);
    EXPECT_CALL(*decoder_filters_[2], decodeComplete()).Times(0);
  } else {
    EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString(""), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  }
  decoder_filters_[1]->callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[2]);

  sendHeaderOnlyResponse();
}

// Encoder mirror of HoldingDecoderFilterNeverResumes. The response stays open until the
// downstream connection is closed.
TEST_P(HttpConnectionManagerImplHeldEndStreamRuntimeTest, HoldingEncoderFilterNeverResumes) {
  setup();
  setupFilterChain(1, 3);
  startResponseWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  if (!endStreamLeftToHoldingFilter()) {
    EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString(""), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*encoder_filters_[0], encodeComplete());
    EXPECT_CALL(response_encoder_, encodeData(BufferString(""), true));
    expectOnDestroy();
    encoder_filters_[1]->callbacks_->continueEncoding();
    return;
  }
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, _)).Times(0);
  EXPECT_CALL(response_encoder_, encodeData(_, _)).Times(0);
  encoder_filters_[1]->callbacks_->continueEncoding();
  testing::Mock::VerifyAndClearExpectations(encoder_filters_[0]);
  testing::Mock::VerifyAndClearExpectations(&response_encoder_);

  doRemoteClose();
}

// The filter holding the end of the stream resumes by continuing, not by injecting. It then sends
// the end of the stream on itself and no longer holds it: a later filter that stops that frame and
// resumes ends the stream.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, HoldingDecoderFilterResumesByContinuing) {
  setup();
  setupFilterChain(3, 2);
  startRequestWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(_, _)).Times(0);
  decoder_filters_[1]->callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[2]);

  // The first filter continues: the end of the stream reaches the second filter, which stops it.
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  decoder_filters_[0]->callbacks_->continueDecoding();

  // The second filter continues, and ends the stream.
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  decoder_filters_[1]->callbacks_->continueDecoding();

  sendHeaderOnlyResponse();
}

// Encoder mirror of HoldingDecoderFilterResumesByContinuing.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, HoldingEncoderFilterResumesByContinuing) {
  setup();
  setupFilterChain(1, 3);
  startResponseWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, _)).Times(0);
  encoder_filters_[1]->callbacks_->continueEncoding();
  testing::Mock::VerifyAndClearExpectations(encoder_filters_[0]);

  // The first filter continues: the end of the stream reaches the second filter, which stops it.
  EXPECT_CALL(*encoder_filters_[1], encodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  encoder_filters_[2]->callbacks_->continueEncoding();

  // The second filter continues, and ends the stream.
  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(BufferString(""), true));
  expectOnDestroy();
  encoder_filters_[1]->callbacks_->continueEncoding();
}

// A filter that stopped the headers and holds the end of the stream sends it on by injecting the
// headers as the end of the stream (i.e. it drops the body). It no longer holds it: a later filter
// that stops those headers and resumes ends the stream.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, InjectDecodedHeadersWithEndStreamReleasesIt) {
  setup();
  setupFilterChain(3, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(false);

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  Buffer::OwnedImpl data("hello");
  decoder_->decodeData(data, true);

  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  decoder_filters_[0]->callbacks_->injectDecodedHeadersToFilterChain(true);

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  decoder_filters_[1]->callbacks_->continueDecoding();

  sendHeaderOnlyResponse();
}

// Encoder mirror of InjectDecodedHeadersWithEndStreamReleasesIt.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, InjectEncodedHeadersWithEndStreamReleasesIt) {
  setup();
  setupFilterChain(1, 3);
  sendHeaderOnlyRequest();

  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startResponse();

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());
  Buffer::OwnedImpl data("hello");
  decoder_filters_.back()->callbacks_->encodeData(data, true);

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  encoder_filters_[2]->callbacks_->injectEncodedHeadersToFilterChain(true);

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(BufferString(""), true));
  expectOnDestroy();
  encoder_filters_[1]->callbacks_->continueEncoding();
}

// Two filters hold the end of the stream one after the other, each followed by a filter that
// stops the headers. Whether the end of the stream is held is evaluated relative to the filter
// that resumes, and the first filter releasing it does not release it for the second one.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, TwoDecoderFiltersHoldEndStreamInTurn) {
  setup();
  setupFilterChain(5, 2);
  startRequestWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  // Filter 1 continues the headers, which filter 3 stops. The end of the stream is with filter 0.
  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[2], decodeData(_, _)).Times(0);
  decoder_filters_[1]->callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[2]);

  // Filter 0 injects the body as the end of the stream, and filter 2 holds it in turn.
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  Buffer::OwnedImpl injected("hello");
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(injected, true);

  // Filter 3 continues the headers only: the end of the stream is now with filter 2.
  EXPECT_CALL(*decoder_filters_[4], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[4], decodeData(_, _)).Times(0);
  EXPECT_CALL(*decoder_filters_[4], decodeComplete()).Times(0);
  decoder_filters_[3]->callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[4]);

  // Filter 2 injects the body, which ends the stream.
  EXPECT_CALL(*decoder_filters_[3], decodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeComplete());
  EXPECT_CALL(*decoder_filters_[4], decodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[4], decodeComplete());
  Buffer::OwnedImpl injected_again("hello");
  decoder_filters_[2]->callbacks_->injectDecodedDataToFilterChain(injected_again, true);

  sendHeaderOnlyResponse();
}

// Filter 0 holds the end of the stream and injects the body in several frames. Filter 2 returns
// StopIterationNoBuffer for a frame that does not end the stream, which does not make it the
// holder of the end of the stream. Filter 1, between them, stops a later frame and resumes: it
// must not end the stream, as filter 0 has not sent the end of the stream on yet. The stream-level
// end of stream flag is not updated by the injections here, as it is not when
// envoy.reloadable_features.ext_proc_inject_data_with_state_update is disabled.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, LaterFilterStoppingDataDoesNotReleaseEndStream) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.ext_proc_inject_data_with_state_update", "false"}});
  setup();
  setupFilterChain(4, 2);

  for (auto* filter : decoder_filters_) {
    EXPECT_CALL(*filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  }
  startRequest(false);

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  Buffer::OwnedImpl data("helloworld!");
  decoder_->decodeData(data, true);

  // Filter 2 takes the first injected frame.
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("hello"), false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString("hello"), false))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  Buffer::OwnedImpl first("hello");
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(first, false);

  // Filter 1 stops the second injected frame.
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("world"), false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  Buffer::OwnedImpl second("world");
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(second, false);

  // Filter 1 continues: the frame goes on, but not as the end of the stream. Nor does filter 2,
  // which resumes in turn, end it.
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString("world"), false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeData(BufferString("world"), false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeComplete()).Times(0);
  decoder_filters_[1]->callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[2]);
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[3]);

  // Filter 0 injects the last frame, which ends the stream.
  for (int i = 1; i < 4; i++) {
    EXPECT_CALL(*decoder_filters_[i], decodeData(BufferString("!"), true))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*decoder_filters_[i], decodeComplete());
  }
  Buffer::OwnedImpl last("!");
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(last, true);

  sendHeaderOnlyResponse();
}

// The first filter holds the body and stops the trailers, while the second one stops the headers.
// When the second filter continues, it does not send the trailers on ahead of the body: they
// follow it when the first filter resumes. This is the work of
// envoy.reloadable_features.filter_manager_forward_held_trailers and is not changed by the handling
// of a held end of stream.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, ContinueDecodingHeadersWithTrailersHeld) {
  setup();
  setupFilterChain(3, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(false);

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  Buffer::OwnedImpl data("hello");
  decoder_->decodeData(data, false);

  EXPECT_CALL(*decoder_filters_[0], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  decoder_->decodeTrailers(makeHeaderMap<TestRequestTrailerMapImpl>({{"x-trailer", "v"}}));

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeTrailers(_)).Times(0);
  EXPECT_CALL(*decoder_filters_[2], decodeTrailers(_)).Times(0);
  decoder_filters_[1]->callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[1]);
  testing::Mock::VerifyAndClearExpectations(decoder_filters_[2]);

  // The first filter injects the body and then continues: the trailers follow the body.
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("hello"), false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString("hello"), false))
      .WillOnce(Return(FilterDataStatus::Continue));
  Buffer::OwnedImpl injected("hello");
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(injected, false);

  EXPECT_CALL(*decoder_filters_[1], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  EXPECT_CALL(*decoder_filters_[2], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  decoder_filters_[0]->callbacks_->continueDecoding();

  sendHeaderOnlyResponse();
}

// Encoder mirror of ContinueDecodingHeadersWithTrailersHeld.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, ContinueEncodingHeadersWithTrailersHeld) {
  setup();
  setupFilterChain(1, 3);
  sendHeaderOnlyRequest();

  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startResponse();

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  Buffer::OwnedImpl data("hello");
  decoder_filters_.back()->callbacks_->encodeData(data, false);

  EXPECT_CALL(*encoder_filters_[2], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  decoder_filters_.back()->callbacks_->encodeTrailers(
      makeHeaderMap<TestResponseTrailerMapImpl>({{"x-trailer", "v"}}));

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[1], encodeTrailers(_)).Times(0);
  EXPECT_CALL(*encoder_filters_[0], encodeTrailers(_)).Times(0);
  EXPECT_CALL(response_encoder_, encodeTrailers(_)).Times(0);
  encoder_filters_[1]->callbacks_->continueEncoding();
  testing::Mock::VerifyAndClearExpectations(encoder_filters_[1]);
  testing::Mock::VerifyAndClearExpectations(encoder_filters_[0]);
  testing::Mock::VerifyAndClearExpectations(&response_encoder_);

  // The first filter injects the body and then continues: the trailers follow the body.
  EXPECT_CALL(*encoder_filters_[1], encodeData(BufferString("hello"), false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("hello"), false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeData(BufferString("hello"), false));
  Buffer::OwnedImpl injected("hello");
  encoder_filters_[2]->callbacks_->injectEncodedDataToFilterChain(injected, false);

  EXPECT_CALL(*encoder_filters_[1], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeTrailers(_));
  expectOnDestroy();
  encoder_filters_[2]->callbacks_->continueEncoding();
}

// The runtime guard is enabled while a stream is in flight, after a later filter has already sent
// the end of the stream on in place of the filter holding it. The end of the stream has then been
// delivered to the filters after it, and they end the stream when they resume.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, RuntimeGuardEnabledAfterEndStreamWasSentOn) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_continue_without_held_end_stream", "false"}});
  setup();
  setupFilterChain(4, 2);
  startRequestWithSecondFilterStoppingHeaders(FilterDataStatus::StopIterationNoBuffer);

  // Filter 1 continues and ends the stream, as the guard is disabled. Filter 2 stops the end of
  // the stream.
  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  decoder_filters_[1]->callbacks_->continueDecoding();

  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_continue_without_held_end_stream", "true"}});

  // Filter 2 continues and ends the stream, although filter 0 never sent the end of it on.
  EXPECT_CALL(*decoder_filters_[3], decodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeComplete());
  decoder_filters_[2]->callbacks_->continueDecoding();

  sendHeaderOnlyResponse();
}

// A filter that moves the frame that ended the stream into the filter manager's buffer and
// returns StopIterationNoBuffer does not hold the end of the stream: the frame is with the filter
// manager, as it is for StopIterationAndBuffer. A later filter that resumes sends it on as the end
// of the stream, and the filters after it do not get it a second time when the first filter
// resumes.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, AddDecodedDataWithNoBufferDoesNotHoldEndStream) {
  setup();
  setupFilterChain(4, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(false);

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        decoder_filters_[0]->callbacks_->addDecodedData(data, true);
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  Buffer::OwnedImpl data("hello");
  decoder_->decodeData(data, true);

  // Filter 1 continues: the buffered body goes on as the end of the stream, and filter 2 stops it.
  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  decoder_filters_[1]->callbacks_->continueDecoding();

  // Filter 0 resumes: filter 1 gets the body it has not seen, and filter 2, which has seen the end
  // of the stream, does not get it again.
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  decoder_filters_[0]->callbacks_->continueDecoding();

  // Filter 2 continues: the body reaches the last filter once, as the end of the stream.
  EXPECT_CALL(*decoder_filters_[3], decodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[3], decodeComplete());
  decoder_filters_[2]->callbacks_->continueDecoding();

  sendHeaderOnlyResponse();
}

// Encoder mirror of AddDecodedDataWithNoBufferDoesNotHoldEndStream. The response is complete once
// the later filter has resumed.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest, AddEncodedDataWithNoBufferDoesNotHoldEndStream) {
  setup();
  setupFilterChain(1, 3);
  sendHeaderOnlyRequest();

  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startResponse();

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        encoder_filters_[2]->callbacks_->addEncodedData(data, true);
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());
  Buffer::OwnedImpl data("hello");
  decoder_filters_.back()->callbacks_->encodeData(data, true);

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("hello"), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(BufferString("hello"), true));
  expectOnDestroy();
  encoder_filters_[1]->callbacks_->continueEncoding();
}

// A filter that stopped the headers injects them as the end of the stream from inside the callback
// for the frame that ended the stream, and returns StopIterationNoBuffer for it. It has sent the
// end of the stream on and does not hold it.
TEST_F(HttpConnectionManagerImplHeldEndStreamTest,
       InjectDecodedHeadersWithEndStreamInDataCallback) {
  setup();
  setupFilterChain(3, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(false);

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        decoder_filters_[0]->callbacks_->injectDecodedHeadersToFilterChain(true);
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  Buffer::OwnedImpl data("hello");
  decoder_->decodeData(data, true);

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(BufferString(""), true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  decoder_filters_[1]->callbacks_->continueDecoding();

  sendHeaderOnlyResponse();
}

TEST_F(HttpConnectionManagerImplHeldEndStreamTest, DecodingEndStreamBufferedByEarlierFilter) {
  testDecodingEndStreamBufferedByEarlierFilter(FilterDataStatus::StopIterationAndBuffer);
}

TEST_F(HttpConnectionManagerImplHeldEndStreamTest, DecodingEndStreamWatermarkedByEarlierFilter) {
  testDecodingEndStreamBufferedByEarlierFilter(FilterDataStatus::StopIterationAndWatermark);
}

TEST_F(HttpConnectionManagerImplHeldEndStreamTest, EncodingEndStreamBufferedByEarlierFilter) {
  testEncodingEndStreamBufferedByEarlierFilter(FilterDataStatus::StopIterationAndBuffer);
}

TEST_F(HttpConnectionManagerImplHeldEndStreamTest, EncodingEndStreamWatermarkedByEarlierFilter) {
  testEncodingEndStreamBufferedByEarlierFilter(FilterDataStatus::StopIterationAndWatermark);
}

// Filter continues headers iteration without ending the stream, then injects a body later.
TEST_F(HttpConnectionManagerImplTest, FilterContinueDontEndStreamInjectBody) {
  setup();
  setupFilterChain(2, 2);

  // Decode filter 0 changes end_stream to false.
  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::ContinueAndDontEndStream));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  // Kick off the incoming data.
  startRequest(true);

  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  // Decode filter 0 injects request body later.
  Buffer::OwnedImpl data("hello");
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(data, true);

  // Encode filter 1 changes end_stream to false.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::ContinueAndDontEndStream));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      makeHeaderMap<TestResponseHeaderMapImpl>({{":status", "200"}}), true, "details");

  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  // Encode filter 1 injects request body later.
  Buffer::OwnedImpl data2("hello");
  encoder_filters_[1]->callbacks_->injectEncodedDataToFilterChain(data2, true);
}

TEST_F(HttpConnectionManagerImplTest, FilterAddBodyContinuation) {
  setup();
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  // Kick off the incoming request.
  startRequest(true);

  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  Buffer::OwnedImpl data("hello");
  decoder_filters_[0]->callbacks_->addDecodedData(data, true);
  decoder_filters_[0]->callbacks_->continueDecoding();

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, true, "details");

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  Buffer::OwnedImpl data2("hello");
  encoder_filters_[1]->callbacks_->addEncodedData(data2, true);
  encoder_filters_[1]->callbacks_->continueEncoding();
}

// This test verifies proper sequences of decodeData() and encodeData() are called
// when all filers return "CONTINUE" in following case:
//
// 3 decode filters:
//
//   filter0->decodeHeaders(_, true)
//     return CONTINUE
//   filter1->decodeHeaders(_, true)
//     filter1->addDecodeData()
//     return CONTINUE
//   filter2->decodeHeaders(_, false)
//     return CONTINUE
//   filter2->decodeData(_, true)
//     return CONTINUE
//
//   filter0->decodeData(, true) is NOT called.
//   filter1->decodeData(, true) is NOT called.
//
// 3 encode filters:
//
//   filter2->encodeHeaders(_, true)
//     return CONTINUE
//   filter1->encodeHeaders(_, true)
//     filter1->addEncodeData()
//     return CONTINUE
//   filter0->decodeHeaders(_, false)
//     return CONTINUE
//   filter0->decodeData(_, true)
//     return CONTINUE
//
//   filter2->encodeData(, true) is NOT called.
//   filter1->encodeData(, true) is NOT called.
//
TEST_F(HttpConnectionManagerImplTest, AddDataWithAllContinue) {
  setup();
  setupFilterChain(3, 3);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    Buffer::OwnedImpl data2("hello");
    decoder_filters_[1]->callbacks_->addDecodedData(data2, true);
    return FilterHeadersStatus::Continue;
  });
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true)).Times(0);
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true)).Times(0);

  // Kick off the incoming data.
  startRequest(true);

  // For encode direction
  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    Buffer::OwnedImpl data2("goodbyte");
    encoder_filters_[1]->callbacks_->addEncodedData(data2, true);
    return FilterHeadersStatus::Continue;
  });
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true)).Times(0);
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true)).Times(0);

  decoder_filters_[2]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[2]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, true, "details");
}

// This test verifies proper sequences of decodeData() and encodeData() are called
// when the first filter is "stopped" and "continue" in following case:
//
// 3 decode filters:
//
//   filter0->decodeHeaders(_, true)
//     return STOP
//   filter0->continueDecoding()
//   filter1->decodeHeaders(_, true)
//     filter1->addDecodeData()
//     return CONTINUE
//   filter2->decodeHeaders(_, false)
//     return CONTINUE
//   filter2->decodeData(_, true)
//     return CONTINUE
//
//   filter0->decodeData(, true) is NOT called.
//   filter1->decodeData(, true) is NOT called.
//
// 3 encode filters:
//
//   filter2->encodeHeaders(_, true)
//     return STOP
//   filter2->continueEncoding()
//   filter1->encodeHeaders(_, true)
//     filter1->addEncodeData()
//     return CONTINUE
//   filter0->decodeHeaders(_, false)
//     return CONTINUE
//   filter0->decodeData(_, true)
//     return CONTINUE
//
//   filter2->encodeData(, true) is NOT called.
//   filter1->encodeData(, true) is NOT called.
//
TEST_F(HttpConnectionManagerImplTest, AddDataWithStopAndContinue) {
  setup();

  setupFilterChain(3, 3);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  // Kick off the request.
  startRequest(true);

  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    Buffer::OwnedImpl data2("hello");
    decoder_filters_[1]->callbacks_->addDecodedData(data2, true);
    return FilterHeadersStatus::Continue;
  });
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  // This fail, it is called twice.
  EXPECT_CALL(*decoder_filters_[2], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true)).Times(0);
  // This fail, it is called once
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true)).Times(0);

  decoder_filters_[0]->callbacks_->continueDecoding();

  // For encode direction
  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());

  decoder_filters_[2]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[2]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, true, "details");

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    Buffer::OwnedImpl data2("goodbyte");
    encoder_filters_[1]->callbacks_->addEncodedData(data2, true);
    return FilterHeadersStatus::Continue;
  });
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());

  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));

  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true)).Times(0);
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true)).Times(0);

  encoder_filters_[2]->callbacks_->continueEncoding();
}

// This test verifies that when recreateStream is executed during the decodeHeader
// phase and returns StopIteration, executing continueDecoding does not proceed with the processing
// of subsequent filters.
TEST_F(HttpConnectionManagerImplTest, CannotContinueDecodingAfterRecreateStream) {
  setup();
  decoder_filters_.push_back(new NiceMock<MockStreamDecoderFilter>());
  decoder_filters_.push_back(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([this](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        bool applied_filters = false;
        if (log_handler_ != nullptr) {
          auto factory = createLogHandlerFactoryCb(log_handler_);
          factory(callbacks);
          applied_filters = true;
        }
        for (int i = 0; i < 2; i++) {
          auto factory =
              createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{decoder_filters_[i]});
          factory(callbacks);
          applied_filters = true;
        }
        return applied_filters;
      })
      .WillOnce(Return(true));

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    decoder_filters_[0]->callbacks_->recreateStream(nullptr);
    return FilterHeadersStatus::StopIteration;
  });

  // Kick off the request.
  startRequest(true);

  // Should not continue headers of filter 1.
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true)).Times(0);
  decoder_filters_[0]->callbacks_->continueDecoding();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// This test verifies that when recreateStream is executed during the encodeHeader
// phase and returns StopIteration, executing continueEncoding does not proceed with the processing
// of subsequent filters.
TEST_F(HttpConnectionManagerImplTest, CannotContinueEncodingAfterRecreateStream) {
  setup();
  decoder_filters_.push_back(new NiceMock<MockStreamDecoderFilter>());
  decoder_filters_.push_back(new NiceMock<MockStreamDecoderFilter>());
  encoder_filters_.push_back(new NiceMock<MockStreamEncoderFilter>());
  encoder_filters_.push_back(new NiceMock<MockStreamEncoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([this](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        bool applied_filters = false;
        if (log_handler_ != nullptr) {
          auto factory = createLogHandlerFactoryCb(log_handler_);
          factory(callbacks);
          applied_filters = true;
        }
        for (int i = 0; i < 2; i++) {
          auto factory =
              createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{decoder_filters_[i]});
          factory(callbacks);
          applied_filters = true;
        }
        for (int i = 0; i < 2; i++) {
          auto factory =
              createEncoderFilterFactoryCb(StreamEncoderFilterSharedPtr{encoder_filters_[i]});
          factory(callbacks);
          applied_filters = true;
        }
        return applied_filters;
      })
      .WillOnce(Return(true));

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  // Kick off the request.
  startRequest(true);

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    decoder_filters_[1]->callbacks_->recreateStream(nullptr);
    return FilterHeadersStatus::StopIteration;
  });

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, true, "details");

  // Should not continue headers of filter 0.
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, true)).Times(0);
  encoder_filters_[1]->callbacks_->continueEncoding();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// Verify that recreateStream() does not crash when the buffered request body was above the high
// watermark. Moving the buffer triggers readDisable(false) via the low watermark callback.
TEST_F(HttpConnectionManagerImplTest, RecreateStreamWithWatermarkedBufferDoesNotCrash) {
  setup();
  decoder_filters_.push_back(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([this](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        bool applied_filters = false;
        if (log_handler_ != nullptr) {
          auto factory = createLogHandlerFactoryCb(log_handler_);
          factory(callbacks);
          applied_filters = true;
        }
        auto factory =
            createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{decoder_filters_[0]});
        factory(callbacks);
        applied_filters = true;
        return applied_filters;
      })
      .WillOnce(Return(true));

  EXPECT_CALL(response_encoder_.stream_, bufferLimit()).WillRepeatedly(Return(1));

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce([this]() -> FilterHeadersStatus {
        Buffer::OwnedImpl data("hello");
        decoder_filters_[0]->callbacks_->addDecodedData(data, /*streaming=*/true);
        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(response_encoder_.stream_, readDisable(true));

  startRequest(true);

  EXPECT_CALL(response_encoder_.stream_, readDisable(false));

  EXPECT_TRUE(decoder_filters_[0]->callbacks_->recreateStream(nullptr));

  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// Use filter direct decode/encodeData() calls without trailers.
TEST_F(HttpConnectionManagerImplTest, FilterDirectDecodeEncodeDataNoTrailers) {
  setup();
  EXPECT_CALL(*route_config_provider_.route_config_, route(_, _, _, _));
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  Buffer::OwnedImpl decode_buffer;
  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce([&](Buffer::Instance& data, bool) {
        decode_buffer.move(data);
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  // Kick off the request.
  EXPECT_CALL(filter_callbacks_.connection_.stream_info_, protocol(Envoy::Http::Protocol::Http11));
  startRequest(true, "hello");

  Buffer::OwnedImpl decoded_data_to_forward;
  decoded_data_to_forward.move(decode_buffer, 2);
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("he"), false))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(decoded_data_to_forward, false);

  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("llo"), true))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(decode_buffer, true);

  // Response path.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));

  Buffer::OwnedImpl encoder_buffer;
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce([&](Buffer::Instance& data, bool) {
        encoder_buffer.move(data);
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, false, "details");
  Buffer::OwnedImpl response_body("response");
  decoder_filters_[1]->callbacks_->encodeData(response_body, true);

  Buffer::OwnedImpl encoded_data_to_forward;
  encoded_data_to_forward.move(encoder_buffer, 3);
  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("res"), false));
  EXPECT_CALL(response_encoder_, encodeData(_, false));
  encoder_filters_[1]->callbacks_->injectEncodedDataToFilterChain(encoded_data_to_forward, false);

  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("ponse"), true));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();
  encoder_filters_[1]->callbacks_->injectEncodedDataToFilterChain(encoder_buffer, true);
}

// Use filter direct decode/encodeData() calls with trailers.
TEST_F(HttpConnectionManagerImplTest, FilterDirectDecodeEncodeDataTrailers) {
  InSequence s;
  setup();

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), false);

    Buffer::OwnedImpl fake_data("hello");
    decoder_->decodeData(fake_data, false);

    RequestTrailerMapPtr trailers{new TestRequestTrailerMapImpl{{"foo", "bar"}}};
    decoder_->decodeTrailers(std::move(trailers));
    return Http::okStatus();
  });

  EXPECT_CALL(*route_config_provider_.route_config_, route(_, _, _, _));
  setupFilterChain(2, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  Buffer::OwnedImpl decode_buffer;
  EXPECT_CALL(*decoder_filters_[0], decodeData(_, false))
      .WillOnce([&](Buffer::Instance& data, bool) {
        decode_buffer.move(data);
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*decoder_filters_[0], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  Buffer::OwnedImpl decoded_data_to_forward;
  decoded_data_to_forward.move(decode_buffer, 2);
  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("he"), false))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(decoded_data_to_forward, false);

  EXPECT_CALL(*decoder_filters_[1], decodeData(BufferString("llo"), false))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  decoder_filters_[0]->callbacks_->injectDecodedDataToFilterChain(decode_buffer, false);

  EXPECT_CALL(*decoder_filters_[1], decodeTrailers(_));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  decoder_filters_[0]->callbacks_->continueDecoding();

  // Response path.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));

  Buffer::OwnedImpl encoder_buffer;
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, false))
      .WillOnce([&](Buffer::Instance& data, bool) {
        encoder_buffer.move(data);
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*encoder_filters_[1], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());

  decoder_filters_[1]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[1]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, false, "details");
  Buffer::OwnedImpl response_body("response");
  decoder_filters_[1]->callbacks_->encodeData(response_body, false);
  decoder_filters_[1]->callbacks_->encodeTrailers(
      ResponseTrailerMapPtr{new TestResponseTrailerMapImpl{{"some", "trailer"}}});

  Buffer::OwnedImpl encoded_data_to_forward;
  encoded_data_to_forward.move(encoder_buffer, 3);
  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("res"), false));
  EXPECT_CALL(response_encoder_, encodeData(_, false));
  encoder_filters_[1]->callbacks_->injectEncodedDataToFilterChain(encoded_data_to_forward, false);

  EXPECT_CALL(*encoder_filters_[0], encodeData(BufferString("ponse"), false));
  EXPECT_CALL(response_encoder_, encodeData(_, false));
  encoder_filters_[1]->callbacks_->injectEncodedDataToFilterChain(encoder_buffer, false);

  EXPECT_CALL(*encoder_filters_[0], encodeTrailers(_));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeTrailers(_));
  expectOnDestroy();
  encoder_filters_[1]->callbacks_->continueEncoding();
}

TEST_F(HttpConnectionManagerImplTest, MultipleFilters) {
  InSequence s;
  setup();

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), false);

    Buffer::OwnedImpl fake_data("hello");
    decoder_->decodeData(fake_data, false);

    Buffer::OwnedImpl fake_data2("world");
    decoder_->decodeData(fake_data2, true);
    return Http::okStatus();
  });

  EXPECT_CALL(*route_config_provider_.route_config_, route(_, _, _, _));
  setupFilterChain(3, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false)).WillOnce([&]() -> FilterHeadersStatus {
    EXPECT_EQ(route_config_provider_.route_config_->route_.get(),
              decoder_filters_[0]->callbacks_->route().ptr());
    EXPECT_EQ(ssl_connection_.get(), decoder_filters_[0]->callbacks_->connection()->ssl().get());
    return FilterHeadersStatus::StopIteration;
  });

  EXPECT_CALL(*decoder_filters_[0], decodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input("1234");
  EXPECT_CALL(filter_callbacks_.connection_.stream_info_, protocol(Envoy::Http::Protocol::Http11));
  conn_manager_->onData(fake_input, false);

  // Mimic a decoder filter that trapped data and now sends it on, since the data was buffered
  // by the first filter, we expect to get it in 1 decodeData() call.
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false)).WillOnce([&]() -> FilterHeadersStatus {
    EXPECT_EQ(route_config_provider_.route_config_->route_.get(),
              decoder_filters_[1]->callbacks_->route().ptr());
    EXPECT_EQ(ssl_connection_.get(), decoder_filters_[1]->callbacks_->connection()->ssl().get());
    return FilterHeadersStatus::StopIteration;
  });
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[2], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());
  decoder_filters_[0]->callbacks_->continueDecoding();

  // Now start encoding and mimic trapping in the encoding filter.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*encoder_filters_[1], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_EQ(ssl_connection_.get(), encoder_filters_[1]->callbacks_->connection()->ssl().get());
  decoder_filters_[2]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[2]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, false, "details");
  Buffer::OwnedImpl response_body("response");
  decoder_filters_[2]->callbacks_->encodeData(response_body, false);
  decoder_filters_[2]->callbacks_->encodeTrailers(
      ResponseTrailerMapPtr{new TestResponseTrailerMapImpl{{"some", "trailer"}}});
  EXPECT_EQ(ssl_connection_.get(), decoder_filters_[2]->callbacks_->connection()->ssl().get());

  // Now finish the encode.
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeData(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(response_encoder_, encodeTrailers(_));
  expectOnDestroy();
  encoder_filters_[1]->callbacks_->continueEncoding();

  EXPECT_EQ(ssl_connection_.get(), encoder_filters_[0]->callbacks_->connection()->ssl().get());
}

TEST(HttpConnectionManagerTracingStatsTest, verifyTracingStats) {
  Stats::IsolatedStoreImpl stats;
  ConnectionManagerTracingStats tracing_stats{CONN_MAN_TRACING_STATS(POOL_COUNTER(stats))};

  ConnectionManagerImpl::chargeTracingStats(Tracing::Reason::ClientForced, tracing_stats);
  EXPECT_EQ(1UL, tracing_stats.client_enabled_.value());

  ConnectionManagerImpl::chargeTracingStats(Tracing::Reason::HealthCheck, tracing_stats);
  ConnectionManagerImpl::chargeTracingStats(Tracing::Reason::NotTraceable, tracing_stats);
  EXPECT_EQ(2UL, tracing_stats.not_traceable_.value());

  ConnectionManagerImpl::chargeTracingStats(Tracing::Reason::Sampling, tracing_stats);
  EXPECT_EQ(1UL, tracing_stats.random_sampling_.value());
}

TEST_F(HttpConnectionManagerImplTest, NoNewStreamWhenOverloaded) {
  Server::OverloadActionState stop_accepting_requests(UnitFloat(0.8));
  ON_CALL(overload_manager_.overload_state_,
          getState(Server::OverloadActionNames::get().StopAcceptingRequests))
      .WillByDefault(ReturnRef(stop_accepting_requests));

  setup();

  EXPECT_CALL(random_, random())
      .WillRepeatedly(Return(static_cast<float>(Random::RandomGenerator::max()) * 0.5));

  // 503 direct response when overloaded.
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("503", headers.getStatusValue());
      });
  std::string response_body;
  EXPECT_CALL(response_encoder_, encodeData(_, true)).WillOnce(AddBufferToString(&response_body));

  startRequest();

  EXPECT_EQ("envoy overloaded", response_body);
  EXPECT_EQ(1U, stats_.named_.downstream_rq_overload_close_.value());
}

TEST_F(HttpConnectionManagerImplTest, DisableHttp1KeepAliveWhenOverloaded) {
  Server::OverloadActionState disable_http_keep_alive(UnitFloat(0.8));
  ON_CALL(overload_manager_.overload_state_,
          getState(Server::OverloadActionNames::get().DisableHttpKeepAlive))
      .WillByDefault(ReturnRef(disable_http_keep_alive));

  codec_->protocol_ = Protocol::Http11;
  setup();

  EXPECT_CALL(random_, random())
      .WillRepeatedly(Return(static_cast<float>(Random::RandomGenerator::max()) * 0.5));

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("close", headers.getConnectionValue());
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
  EXPECT_EQ(1U, stats_.named_.downstream_cx_overload_disable_keepalive_.value());
}

// Verify that HTTP2 connections will receive a GOAWAY message when the overload action is
// triggered.
TEST_F(HttpConnectionManagerImplTest, DisableHttp2KeepAliveWhenOverloaded) {
  Server::OverloadActionState disable_http_keep_alive = Server::OverloadActionState::saturated();
  ON_CALL(overload_manager_.overload_state_,
          getState(Server::OverloadActionNames::get().DisableHttpKeepAlive))
      .WillByDefault(ReturnRef(disable_http_keep_alive));

  codec_->protocol_ = Protocol::Http2;
  setup();
  EXPECT_CALL(*codec_, shutdownNotice);

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    EXPECT_EQ(1U, stats_.named_.downstream_cx_http2_idle_.value());
    decoder_ = &conn_manager_->newStream(response_encoder_);
    EXPECT_EQ(0U, stats_.named_.downstream_cx_http2_idle_.value());
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true));

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
  Mock::VerifyAndClearExpectations(codec_);
  EXPECT_EQ(1, stats_.named_.downstream_cx_overload_disable_keepalive_.value());
}

TEST_F(HttpConnectionManagerImplTest, CodecCreationLoadShedPointCanCloseConnection) {
  Server::MockLoadShedPoint close_connection_creating_codec_point;
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmCodecCreation))
      .WillOnce(Return(&close_connection_creating_codec_point));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmDecodeHeaders))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayOnDispatch))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayAndCloseOnDispatch))
      .WillOnce(Return(nullptr));

  setup();

  EXPECT_CALL(close_connection_creating_codec_point, shouldShedLoad()).WillOnce(Return(true));
  EXPECT_CALL(filter_callbacks_.connection_, close(_, _));

  Buffer::OwnedImpl fake_input("hello");
  conn_manager_->onData(fake_input, false);

  delete codec_;
  EXPECT_EQ(1U, stats_.named_.downstream_rq_overload_close_.value());
  EXPECT_TRUE(filter_callbacks_.connection().streamInfo().hasResponseFlag(
      StreamInfo::CoreResponseFlag::OverloadManager));
}

TEST_F(HttpConnectionManagerImplTest, CodecCreationLoadShedPointBypasscheck) {
  Server::MockLoadShedPoint close_connection_creating_codec_point;
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmCodecCreation))
      .WillOnce(Return(&close_connection_creating_codec_point));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmDecodeHeaders))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HttpDownstreamFilterCheck))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayOnDispatch))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayAndCloseOnDispatch))
      .WillOnce(Return(nullptr));

  setup();

  EXPECT_CALL(close_connection_creating_codec_point, shouldShedLoad()).WillOnce(Return(false));

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    conn_manager_->newStream(response_encoder_);
    data.drain(2);
    return Http::okStatus();
  });

  Buffer::OwnedImpl fake_input("12");
  conn_manager_->onData(fake_input, false);
  conn_manager_->onEvent(Network::ConnectionEvent::RemoteClose);
  EXPECT_EQ(0U, stats_.named_.downstream_rq_overload_close_.value());
  EXPECT_FALSE(filter_callbacks_.connection().streamInfo().hasResponseFlag(
      StreamInfo::CoreResponseFlag::OverloadManager));
}

TEST_F(HttpConnectionManagerImplTest, DecodeHeaderLoadShedPointCanRejectNewStreams) {
  Server::MockLoadShedPoint accept_new_stream_point;
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmDecodeHeaders))
      .WillOnce(Return(&accept_new_stream_point));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmCodecCreation))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HttpDownstreamFilterCheck))
      .WillRepeatedly(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayOnDispatch))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayAndCloseOnDispatch))
      .WillOnce(Return(nullptr));

  setup();
  setupFilterChain(1, 0);

  EXPECT_CALL(accept_new_stream_point, shouldShedLoad()).WillOnce(Return(true));

  // 503 direct response when overloaded.
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("503", headers.getStatusValue());
      });
  std::string response_body;
  EXPECT_CALL(response_encoder_, encodeData(_, true)).WillOnce(AddBufferToString(&response_body));

  startRequest();

  EXPECT_EQ("envoy overloaded", response_body);
  EXPECT_EQ(1U, stats_.named_.downstream_rq_overload_close_.value());

  // Let the load shed point allow a new stream.
  EXPECT_CALL(accept_new_stream_point, shouldShedLoad()).WillOnce(Return(false));
  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  startRequest(true);

  // Clean up.
  EXPECT_CALL(response_encoder_, encodeHeaders(_, true));
  expectOnDestroy();

  decoder_filters_[0]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[0]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, true, "details");
}

TEST_F(HttpConnectionManagerImplTest, GoAwayLoadShedPoint) {
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.http2_fix_goaway_loadshed_point")) {
    GTEST_SKIP();
  }
  Server::MockLoadShedPoint goaway_point;
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmDecodeHeaders))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmCodecCreation))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HttpDownstreamFilterCheck))
      .WillRepeatedly(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayOnDispatch))
      .WillOnce(Return(&goaway_point));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayAndCloseOnDispatch))
      .WillOnce(Return(nullptr));

  setup();
  setupFilterChain(1, 0);

  EXPECT_CALL(goaway_point, shouldShedLoad()).WillOnce(Return(true));

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("200", headers.getStatusValue());
      });

  // The client will see a warning GOAWAY, but no final GOAWAY.
  EXPECT_CALL(*codec_, shutdownNotice());
  EXPECT_CALL(*codec_, goAway()).Times(0);

  startRequest();

  // Clean up.
  expectOnDestroy();

  decoder_filters_[0]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[0]->callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, true, "details");
}

TEST_F(HttpConnectionManagerImplTest, GoAwayAndCloseLoadShedPoint) {
  if (!Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.http2_fix_goaway_loadshed_point")) {
    GTEST_SKIP();
  }
  Server::MockLoadShedPoint goaway_and_close_point;
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmDecodeHeaders))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HcmCodecCreation))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().HttpDownstreamFilterCheck))
      .WillRepeatedly(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayOnDispatch))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(overload_manager_,
              getLoadShedPoint(Server::LoadShedPointName::get().H2ServerGoAwayAndCloseOnDispatch))
      .WillOnce(Return(&goaway_and_close_point));

  setup();

  EXPECT_CALL(goaway_and_close_point, shouldShedLoad()).WillOnce(Return(true));

  EXPECT_CALL(response_encoder_, encodeHeaders(_, _)).Times(0);

  // The client will see the warning GOAWAY and final GOAWAY immediately afterward.
  EXPECT_CALL(*codec_, shutdownNotice());
  EXPECT_CALL(*codec_, goAway());

  // Gives the connection manager an event to handle.
  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);

  // No cleanup because the filter chain is not even created.
}

TEST_F(HttpConnectionManagerImplTest, TestStopAllIterationAndBufferOnDecodingPathFirstFilter) {
  setup(SetupOpts().setTracing(false));
  setUpEncoderAndDecoder(true, true);

  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  // Verify that once the decoder_filters_[0]'s continueDecoding() is called, decoder_filters_[1]'s
  // decodeHeaders() is called, and both filters receive data and trailers consequently.
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, _))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeData(_, _)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, _)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  decoder_filters_[0]->callbacks_->continueDecoding();

  doRemoteClose();
}

TEST_F(HttpConnectionManagerImplTest, TestStopAllIterationAndBufferOnDecodingPathSecondFilter) {
  setup(SetupOpts().setTracing(false));
  setUpEncoderAndDecoder(true, false);

  // Verify headers go through both filters, and data and trailers go through the first filter only.
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, _))
      .WillOnce(Return(FilterHeadersStatus::StopAllIterationAndBuffer));
  EXPECT_CALL(*decoder_filters_[0], decodeData(_, _)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[0], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  // Verify that once the decoder_filters_[1]'s continueDecoding() is called, both data and trailers
  // go through the second filter.
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, _)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  decoder_filters_[1]->callbacks_->continueDecoding();

  doRemoteClose();
}

TEST_F(HttpConnectionManagerImplTest, TestStopAllIterationAndBufferOnEncodingPath) {
  setup(SetupOpts().setTracing(false));
  setUpEncoderAndDecoder(false, false);
  sendRequestHeadersAndData();

  // encoder_filters_[1] is the first filter in the chain.
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce([&](HeaderMap&, bool) -> FilterHeadersStatus {
        return FilterHeadersStatus::StopAllIterationAndBuffer;
      });
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[0]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), false, "details");

  // Invoke encodeData while all iteration is stopped and make sure the filters do not have
  // encodeData called.
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, _)).Times(0);
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, _)).Times(0);
  Buffer::OwnedImpl response_body("response");
  decoder_filters_[0]->callbacks_->encodeData(response_body, false);
  decoder_filters_[0]->callbacks_->encodeTrailers(
      ResponseTrailerMapPtr{new TestResponseTrailerMapImpl{{"some", "trailer"}}});

  // Verify that once encoder_filters_[1]'s continueEncoding() is called, encoder_filters_[0]'s
  // encodeHeaders() is called, and both filters receive data and trailers consequently.
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, _))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, _)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, _)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeData(_, _));
  EXPECT_CALL(*encoder_filters_[1], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeTrailers(_));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  expectOnDestroy();
  encoder_filters_[1]->callbacks_->continueEncoding();
}

TEST_F(HttpConnectionManagerImplTest, InboundOnlyDrainNoConnectionCloseForOutbound) {
  // This test covers the legacy path where drain-close is decided by polling the DrainDecision.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  std::string yaml = R"EOF(
address:
  socket_address: { address: 127.0.0.1, port_value: 1234 }
metadata: { filter_metadata: { com.bar.foo: { baz: test_value } } }
traffic_direction: OUTBOUND
  )EOF";
  auto cfg = Server::parseListenerFromV3Yaml(yaml);
  const Network::ListenerInfo& listener_info = Server::Configuration::FakeListenerInfo(cfg);
  EXPECT_CALL(factory_context_, listenerInfo()).WillOnce(ReturnRef(listener_info));
  setup();

  // In this scenario, we have an inbound only drain, but the conn manager for an outbound listener
  // is checking to see if it should drain. We set the expectation here that the answer is no,
  // so we SHOULDN'T see a connection close header.
  EXPECT_CALL(drain_close_, drainClose(Network::DrainDirection::All)).WillOnce(Return(false));

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_NE("close", headers.getConnectionValue());
      });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);
}

TEST_F(HttpConnectionManagerImplTest, InboundOnlyDrainConnectionCloseForInbound) {
  // This test covers the legacy path where drain-close is decided by polling the DrainDecision.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  std::string yaml = R"EOF(
address:
  socket_address: { address: 127.0.0.1, port_value: 1234 }
metadata: { filter_metadata: { com.bar.foo: { baz: test_value } } }
traffic_direction: INBOUND
  )EOF";
  auto cfg = Server::parseListenerFromV3Yaml(yaml);
  const Network::ListenerInfo& listener_info = Server::Configuration::FakeListenerInfo(cfg);
  EXPECT_CALL(factory_context_, listenerInfo()).WillOnce(ReturnRef(listener_info));
  setup();

  // In this scenario, we have an inbound only drain, and the conn manager for an inbound listener
  // is checking to see if it should drain. We set the expectation here that the answer is yes,
  // so we SHOULD see a connection close header.
  EXPECT_CALL(drain_close_, drainClose(Network::DrainDirection::InboundOnly))
      .WillOnce(Return(true));

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("close", headers.getConnectionValue());
      });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);
}

TEST_F(HttpConnectionManagerImplTest, DisableKeepAliveWhenDraining) {
  // This test covers the legacy path where drain-close is decided by polling the DrainDecision.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  setup();

  EXPECT_CALL(drain_close_, drainClose(Network::DrainDirection::All)).WillOnce(Return(true));

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("close", headers.getConnectionValue());
      });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);
}

// Equivalent of DisableKeepAliveWhenDraining using the connection-level drain path: the connection
// is notified via onDrain() (Immediate strategy) and the HTTP/1.1 "Connection: close" response is
// driven from that event rather than by polling the DrainDecision (which must not be consulted).
TEST_F(HttpConnectionManagerImplTest, DisableKeepAliveWhenDrainingViaConnectionDrain) {
  setup();

  EXPECT_CALL(drain_close_, drainClose(_)).Times(0);
  filter_callbacks_.connection_.raiseConnectionDrain(
      Network::ConnectionDrainEvent{{}, Server::DrainStrategy::Immediate});

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("close", headers.getConnectionValue());
      });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);
}

// Equivalent of InboundOnlyDrainConnectionCloseForInbound using the connection-level drain path. In
// production the listener manager only notifies inbound listeners for an InboundOnly server drain,
// so an inbound connection receives onDrain() and drains. Here we deliver that notification and
// verify the "close" header; the DrainDecision must not be polled.
TEST_F(HttpConnectionManagerImplTest, InboundOnlyDrainConnectionCloseForInboundViaConnectionDrain) {
  std::string yaml = R"EOF(
address:
  socket_address: { address: 127.0.0.1, port_value: 1234 }
metadata: { filter_metadata: { com.bar.foo: { baz: test_value } } }
traffic_direction: INBOUND
  )EOF";
  auto cfg = Server::parseListenerFromV3Yaml(yaml);
  const Network::ListenerInfo& listener_info = Server::Configuration::FakeListenerInfo(cfg);
  EXPECT_CALL(factory_context_, listenerInfo()).WillOnce(ReturnRef(listener_info));
  setup();

  EXPECT_CALL(drain_close_, drainClose(_)).Times(0);
  filter_callbacks_.connection_.raiseConnectionDrain(
      Network::ConnectionDrainEvent{{}, Server::DrainStrategy::Immediate});

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("close", headers.getConnectionValue());
      });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);
}

// Equivalent of InboundOnlyDrainNoConnectionCloseForOutbound using the connection-level drain path.
// In production an outbound listener is NOT notified for an InboundOnly server drain, so its
// connections never receive onDrain(). Here we omit the notification and verify no "close" header
// is added; the DrainDecision must not be polled.
TEST_F(HttpConnectionManagerImplTest,
       InboundOnlyDrainNoConnectionCloseForOutboundViaConnectionDrain) {
  std::string yaml = R"EOF(
address:
  socket_address: { address: 127.0.0.1, port_value: 1234 }
metadata: { filter_metadata: { com.bar.foo: { baz: test_value } } }
traffic_direction: OUTBOUND
  )EOF";
  auto cfg = Server::parseListenerFromV3Yaml(yaml);
  const Network::ListenerInfo& listener_info = Server::Configuration::FakeListenerInfo(cfg);
  EXPECT_CALL(factory_context_, listenerInfo()).WillOnce(ReturnRef(listener_info));
  setup();

  // The outbound connection is never notified of the inbound-only drain, and the DrainDecision is
  // not polled, so no drain-close occurs.
  EXPECT_CALL(drain_close_, drainClose(_)).Times(0);

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", "GET"}, {"connection", "keep-alive"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_NE("close", headers.getConnectionValue());
      });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);
}

TEST_F(HttpConnectionManagerImplTest, TestSessionTrace) {
  setup();

  // Set up the codec.
  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    data.drain(4);
    return Http::okStatus();
  });
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  setupFilterChain(1, 1);

  // Create a new stream
  decoder_ = &conn_manager_->newStream(response_encoder_);

  // Send headers to that stream, and verify we both set and clear the tracked object.
  {
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};

    EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, pushTrackedObject(_))
        .Times(1)
        .WillOnce([](const ScopeTrackedObject* object) -> void {
          ASSERT(object != nullptr); // On the first call, this should be the active stream.
          std::stringstream out;
          object->dumpState(out);
          std::string state = out.str();
          EXPECT_THAT(state,
                      testing::HasSubstr("filter_manager_callbacks_.requestHeaders():   null"));
          EXPECT_THAT(state, testing::HasSubstr("protocol_: 1"));
        });
    EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, popTrackedObject(_));
    EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
        .WillOnce([](HeaderMap&, bool) -> FilterHeadersStatus {
          return FilterHeadersStatus::StopIteration;
        });
    decoder_->decodeHeaders(std::move(headers), false);
  }

  // Send trailers to that stream, and verify by this point headers are in logged state.
  {
    RequestTrailerMapPtr trailers{new TestRequestTrailerMapImpl{{"foo", "bar"}}};
    EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, pushTrackedObject(_))
        .Times(1)
        .WillOnce([](const ScopeTrackedObject* object) -> void {
          ASSERT(object != nullptr); // On the first call, this should be the active stream.
          std::stringstream out;
          object->dumpState(out);
          std::string state = out.str();
          EXPECT_THAT(state, testing::HasSubstr("filter_manager_callbacks_.requestHeaders(): \n"));
          EXPECT_THAT(state, testing::HasSubstr("':authority', 'host'\n"));
          EXPECT_THAT(state, testing::HasSubstr("protocol_: 1"));
        });
    EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, popTrackedObject(_));
    EXPECT_CALL(*decoder_filters_[0], decodeComplete());
    EXPECT_CALL(*decoder_filters_[0], decodeTrailers(_))
        .WillOnce(Return(FilterTrailersStatus::StopIteration));
    decoder_->decodeTrailers(std::move(trailers));
  }

  expectOnDestroy();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// SRDS no scope found.
TEST_F(HttpConnectionManagerImplTest, TestSrdsRouteNotFound) {
  setup(SetupOpts().setUseSrds(true));
  setupFilterChain(1, 0); // Recreate the chain for second stream.

  EXPECT_CALL(*static_cast<const Router::MockScopeKeyBuilder*>(scopeKeyBuilder().ptr()),
              computeScopeKey(_))
      .Times(2);
  EXPECT_CALL(*static_cast<const Router::MockScopedConfig*>(
                  scopedRouteConfigProvider()->config<Router::ScopedConfig>().get()),
              getRouteConfig(_))
      .Times(2)
      .WillRepeatedly(Return(nullptr));
  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":method", "GET"}, {":path", "/foo"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    EXPECT_FALSE(decoder_filters_[0]->callbacks_->route().has_value());
    return FilterHeadersStatus::StopIteration;
  });
  EXPECT_CALL(*decoder_filters_[0], decodeComplete()); // end_stream=true.

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  expectOnDestroy();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// SRDS updating scopes affects routing.
TEST_F(HttpConnectionManagerImplTest, TestSrdsUpdate) {
  setup(SetupOpts().setUseSrds(true));

  EXPECT_CALL(*static_cast<const Router::MockScopeKeyBuilder*>(scopeKeyBuilder().ptr()),
              computeScopeKey(_))
      .Times(3);
  EXPECT_CALL(*static_cast<const Router::MockScopedConfig*>(
                  scopedRouteConfigProvider()->config<Router::ScopedConfig>().get()),
              getRouteConfig(_))
      .Times(3)
      .WillOnce(Return(nullptr))
      .WillOnce(Return(nullptr))        // refreshCachedRoute first time.
      .WillOnce(Return(route_config_)); // triggered by callbacks_->route(), SRDS now updated.
  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":method", "GET"}, {":path", "/foo"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });
  const std::string fake_cluster1_name = "fake_cluster1";
  std::shared_ptr<Router::MockRoute> route1 = std::make_shared<NiceMock<Router::MockRoute>>();
  EXPECT_CALL(route1->route_entry_, clusterName()).WillRepeatedly(ReturnRef(fake_cluster1_name));
  std::shared_ptr<Upstream::MockThreadLocalCluster> fake_cluster1 =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).WillOnce(Return(fake_cluster1.get()));
  EXPECT_CALL(*route_config_, route(_, _, _, _))
      .WillOnce(Return(Router::VirtualHostRoute{route1->virtual_host_, route1}));
  // First no-scope-found request will be handled by decoder_filters_[0].
  setupFilterChain(1, 0);
  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    EXPECT_FALSE(decoder_filters_[0]->callbacks_->route().has_value());

    // The virtual host and the route will be stored in the stream info.
    EXPECT_FALSE(decoder_filters_[0]->callbacks_->streamInfo().virtualHost().has_value());
    EXPECT_FALSE(decoder_filters_[0]->callbacks_->streamInfo().route().has_value());

    // Clear route and next call on callbacks_->route() will trigger a re-snapping of the
    // snapped_route_config_.
    decoder_filters_[0]->callbacks_->downstreamCallbacks()->clearRouteCache();

    // Now route config provider returns something.
    EXPECT_EQ(route1.get(), decoder_filters_[0]->callbacks_->route().ptr());
    EXPECT_EQ(fake_cluster1->info().get(), decoder_filters_[0]->callbacks_->clusterInfo().ptr());

    // The virtual host and the route will be stored in the stream info.
    EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().virtualHost().ptr(),
              route1->virtual_host_.get());
    EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().route().ptr(), route1.get());

    return FilterHeadersStatus::StopIteration;

    return FilterHeadersStatus::StopIteration;
  });
  EXPECT_CALL(*decoder_filters_[0], decodeComplete()); // end_stream=true.
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  expectOnDestroy();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// SRDS Scope header update cause cross-scope reroute.
TEST_F(HttpConnectionManagerImplTest, TestSrdsCrossScopeReroute) {
  setup(SetupOpts().setUseSrds(true));

  std::shared_ptr<Router::MockConfig> route_config1 =
      std::make_shared<NiceMock<Router::MockConfig>>();
  std::shared_ptr<Router::MockConfig> route_config2 =
      std::make_shared<NiceMock<Router::MockConfig>>();
  std::shared_ptr<Router::MockRoute> route1 = std::make_shared<NiceMock<Router::MockRoute>>();
  std::shared_ptr<Router::MockRoute> route2 = std::make_shared<NiceMock<Router::MockRoute>>();
  EXPECT_CALL(*route_config1, route(_, _, _, _))
      .WillRepeatedly(Return(Router::VirtualHostRoute{route1->virtual_host_, route1}));
  EXPECT_CALL(*route_config2, route(_, _, _, _))
      .WillRepeatedly(Return(Router::VirtualHostRoute{route2->virtual_host_, route2}));
  EXPECT_CALL(*static_cast<const Router::MockScopeKeyBuilder*>(scopeKeyBuilder().ptr()),
              computeScopeKey(_))
      .Times(3)
      .WillRepeatedly([&](const HeaderMap& headers) -> Router::ScopeKeyPtr {
        auto& test_headers = dynamic_cast<const TestRequestHeaderMapImpl&>(headers);
        if (test_headers.get_("scope_key") == "foo") {
          Router::ScopeKey key;
          return std::make_unique<Router::ScopeKey>(std::move(key));
        }
        return nullptr;
      });
  EXPECT_CALL(*static_cast<const Router::MockScopedConfig*>(
                  scopedRouteConfigProvider()->config<Router::ScopedConfig>().get()),
              getRouteConfig(_))
      // 1. Snap scoped route config;
      // 2. refreshCachedRoute (both in decodeHeaders(headers,end_stream);
      // 3. then refreshCachedRoute triggered by decoder_filters_[1]->callbacks_->route().
      .Times(3)
      .WillRepeatedly([&](const Router::ScopeKeyPtr& scope_key) -> Router::ConfigConstSharedPtr {
        if (scope_key != nullptr) {
          return route_config1;
        }
        return route_config2;
      });
  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":method", "GET"}, {"scope_key", "foo"}, {":path", "/foo"}}};
    decoder_->decodeHeaders(std::move(headers), false);
    data.drain(4);
    return Http::okStatus();
  });
  setupFilterChain(2, 0);
  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce([&](Http::HeaderMap& headers, bool) -> FilterHeadersStatus {
        EXPECT_EQ(route1.get(), decoder_filters_[0]->callbacks_->route().ptr());

        // The virtual host and the route will be stored in the stream info.
        EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().virtualHost().ptr(),
                  route1->virtual_host_.get());
        EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().route().ptr(), route1.get());

        auto& test_headers = dynamic_cast<TestRequestHeaderMapImpl&>(headers);
        // Clear cached route and change scope key to "bar".
        decoder_filters_[0]->callbacks_->downstreamCallbacks()->clearRouteCache();
        test_headers.remove("scope_key");
        test_headers.addCopy("scope_key", "bar");
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce([&](Http::HeaderMap& headers, bool) -> FilterHeadersStatus {
        auto& test_headers = dynamic_cast<TestRequestHeaderMapImpl&>(headers);
        EXPECT_EQ(test_headers.get_("scope_key"), "bar");
        // Route now switched to route2 as header "scope_key" has changed.
        EXPECT_EQ(route2.get(), decoder_filters_[1]->callbacks_->route().ptr());

        // The virtual host and the route will be stored in the stream info.
        EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().virtualHost().ptr(),
                  route2->virtual_host_.get());
        EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().route().ptr(), route2.get());

        return FilterHeadersStatus::StopIteration;
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  expectOnDestroy();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// SRDS scoped RouteConfiguration found and route found.
TEST_F(HttpConnectionManagerImplTest, TestSrdsRouteFound) {
  setup(SetupOpts().setUseSrds(true));
  setupFilterChain(1, 0);

  const std::string fake_cluster1_name = "fake_cluster1";
  std::shared_ptr<Router::MockRoute> route1 = std::make_shared<NiceMock<Router::MockRoute>>();
  EXPECT_CALL(route1->route_entry_, clusterName()).WillRepeatedly(ReturnRef(fake_cluster1_name));
  std::shared_ptr<Upstream::MockThreadLocalCluster> fake_cluster1 =
      std::make_shared<NiceMock<Upstream::MockThreadLocalCluster>>();
  EXPECT_CALL(cluster_manager_, getThreadLocalCluster(_)).WillOnce(Return(fake_cluster1.get()));
  EXPECT_CALL(*static_cast<const Router::MockScopeKeyBuilder*>(scopeKeyBuilder().ptr()),
              computeScopeKey(_))
      .Times(2);
  EXPECT_CALL(*scopedRouteConfigProvider()->config<Router::MockScopedConfig>(), getRouteConfig(_))
      // 1. decodeHeaders() snapping route config.
      // 2. refreshCachedRoute() later in the same decodeHeaders().
      .Times(2);
  EXPECT_CALL(
      *static_cast<const Router::MockConfig*>(
          scopedRouteConfigProvider()->config<Router::MockScopedConfig>()->route_config_.get()),
      route(_, _, _, _))
      .WillOnce(Return(Router::VirtualHostRoute{route1->virtual_host_, route1}));
  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":method", "GET"}, {":path", "/foo"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });
  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true)).WillOnce([&]() -> FilterHeadersStatus {
    EXPECT_EQ(route1.get(), decoder_filters_[0]->callbacks_->route().ptr());
    EXPECT_EQ(fake_cluster1->info().get(), decoder_filters_[0]->callbacks_->clusterInfo().ptr());

    // The virtual host and the route will be stored in the stream info.
    EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().virtualHost().ptr(),
              route1->virtual_host_.get());
    EXPECT_EQ(decoder_filters_[0]->callbacks_->streamInfo().route().ptr(), route1.get());

    return FilterHeadersStatus::StopIteration;
  });
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  expectOnDestroy();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

TEST_F(HttpConnectionManagerImplTest, NewConnection) {
  setup(SetupOpts().setUseSrds(true));

  filter_callbacks_.connection_.stream_info_.protocol_ = std::nullopt;
  EXPECT_CALL(filter_callbacks_.connection_.stream_info_, protocol());
  EXPECT_EQ(Network::FilterStatus::Continue, conn_manager_->onNewConnection());
  EXPECT_EQ(0U, stats_.named_.downstream_cx_http3_total_.value());
  EXPECT_EQ(0U, stats_.named_.downstream_cx_http3_active_.value());
  EXPECT_EQ(0U, stats_.named_.downstream_cx_http3_idle_.value());

  filter_callbacks_.connection_.stream_info_.protocol_ = Envoy::Http::Protocol::Http3;
  codec_->protocol_ = Http::Protocol::Http3;
  EXPECT_CALL(filter_callbacks_.connection_.stream_info_, protocol());
  EXPECT_CALL(*codec_, protocol()).Times(AtLeast(1));
  EXPECT_EQ(Network::FilterStatus::StopIteration, conn_manager_->onNewConnection());
  EXPECT_EQ(1U, stats_.named_.downstream_cx_http3_total_.value());
  EXPECT_EQ(1U, stats_.named_.downstream_cx_http3_active_.value());
  EXPECT_EQ(1U, stats_.named_.downstream_cx_http3_idle_.value());
}

TEST_F(HttpConnectionManagerImplTest, HeaderOnlyRequestAndResponseUsingHttp3) {
  setup(SetupOpts().setTracing(false));

  filter_callbacks_.connection_.stream_info_.protocol_ = Envoy::Http::Protocol::Http3;
  codec_->protocol_ = Http::Protocol::Http3;
  EXPECT_EQ(Network::FilterStatus::StopIteration, conn_manager_->onNewConnection());
  EXPECT_EQ(1U, stats_.named_.downstream_cx_http3_idle_.value());

  // Store the basic request encoder during filter chain setup.
  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(*filter, decodeHeaders(_, true))
      .WillOnce([&](RequestHeaderMap& headers, bool) -> FilterHeadersStatus {
        EXPECT_NE(nullptr, headers.ForwardedFor());
        EXPECT_EQ("http", headers.getForwardedProtoValue());
        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(*filter, setDecoderFilterCallbacks(_));

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, deferredDelete_(_));

  // Pretend to get a new stream and then fire a headers only request into it. Then we respond into
  // the filter.
  RequestDecoder& decoder = conn_manager_->newStream(response_encoder_);
  EXPECT_EQ(0U, stats_.named_.downstream_cx_http3_idle_.value());
  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  decoder.decodeHeaders(std::move(headers), true);

  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  filter->callbacks_->streamInfo().setResponseCodeDetails("");
  filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

  EXPECT_EQ(1U, stats_.named_.downstream_rq_2xx_.value());
  EXPECT_EQ(1U, listener_stats_.downstream_rq_2xx_.value());
  EXPECT_EQ(1U, stats_.named_.downstream_rq_completed_.value());
  EXPECT_EQ(1U, listener_stats_.downstream_rq_completed_.value());
  EXPECT_EQ(1U, stats_.named_.downstream_cx_http3_total_.value());
  filter_callbacks_.connection_.dispatcher_.clearDeferredDeleteList();
  response_encoder_.stream_.codec_callbacks_->onCodecEncodeComplete();
  response_encoder_.stream_.codec_callbacks_ = nullptr;
  EXPECT_EQ(1U, stats_.named_.downstream_cx_http3_idle_.value());
  conn_manager_.reset();
  EXPECT_EQ(0U, stats_.named_.downstream_cx_http3_active_.value());
  EXPECT_EQ(0U, stats_.named_.downstream_cx_http3_idle_.value());
}

namespace {

class SimpleType : public StreamInfo::FilterState::Object {
public:
  SimpleType(int value) : value_(value) {}
  int access() const { return value_; }

private:
  int value_;
};

} // namespace

TEST_F(HttpConnectionManagerImplTest, ConnectionFilterState) {
  filter_callbacks_.connection_.stream_info_.filter_state_->setData(
      "connection_provided_data", std::make_shared<SimpleType>(555));

  setup(SetupOpts().setTracing(false));
  setupFilterChain(1, 0, /* num_requests = */ 3);

  EXPECT_CALL(*codec_, dispatch(_)).Times(2).WillRepeatedly([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    return Http::okStatus();
  });
  {
    InSequence s;
    EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
        .WillOnce([this](HeaderMap&, bool) -> FilterHeadersStatus {
          decoder_filters_[0]->callbacks_->streamInfo().filterState()->setData(
              "per_filter_chain", std::make_unique<SimpleType>(1),
              StreamInfo::FilterState::LifeSpan::FilterChain);
          decoder_filters_[0]->callbacks_->streamInfo().filterState()->setData(
              "per_downstream_request", std::make_unique<SimpleType>(2),
              StreamInfo::FilterState::LifeSpan::Request);
          decoder_filters_[0]->callbacks_->streamInfo().filterState()->setData(
              "per_downstream_connection", std::make_unique<SimpleType>(3),
              StreamInfo::FilterState::LifeSpan::Connection);
          return FilterHeadersStatus::StopIteration;
        });
    EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
        .WillOnce([this](HeaderMap&, bool) -> FilterHeadersStatus {
          EXPECT_FALSE(
              decoder_filters_[1]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "per_filter_chain"));
          EXPECT_TRUE(
              decoder_filters_[1]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "per_downstream_request"));
          EXPECT_TRUE(
              decoder_filters_[1]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "per_downstream_connection"));
          EXPECT_TRUE(
              decoder_filters_[1]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "connection_provided_data"));
          return FilterHeadersStatus::StopIteration;
        });
    EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, true))
        .WillOnce([this](HeaderMap&, bool) -> FilterHeadersStatus {
          EXPECT_FALSE(
              decoder_filters_[2]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "per_filter_chain"));
          EXPECT_FALSE(
              decoder_filters_[2]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "per_downstream_request"));
          EXPECT_TRUE(
              decoder_filters_[2]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "per_downstream_connection"));
          EXPECT_TRUE(
              decoder_filters_[1]->callbacks_->streamInfo().filterState()->hasData<SimpleType>(
                  "connection_provided_data"));
          return FilterHeadersStatus::StopIteration;
        });
  }

  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[0], onStreamComplete());
  EXPECT_CALL(*decoder_filters_[0], onDestroy());
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());
  EXPECT_CALL(*decoder_filters_[2], decodeComplete());

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);
  decoder_filters_[0]->callbacks_->recreateStream(nullptr);
  conn_manager_->onData(fake_input, false);

  // The connection life time data should have been written to the connection filter state.
  EXPECT_TRUE(filter_callbacks_.connection_.stream_info_.filter_state_->hasData<SimpleType>(
      "per_downstream_connection"));
  EXPECT_CALL(*decoder_filters_[1], onStreamComplete());
  EXPECT_CALL(*decoder_filters_[1], onDestroy());
  EXPECT_CALL(*decoder_filters_[2], onStreamComplete());
  EXPECT_CALL(*decoder_filters_[2], onDestroy());
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

TEST_F(HttpConnectionManagerImplTest, RequestRejectedViaIPDetection) {
  OriginalIPRejectRequestOptions reject_options = {Http::Code::Forbidden, "ip detection failed"};
  auto extension = getCustomHeaderExtension("x-ip", reject_options);
  ip_detection_extensions_.push_back(extension);

  use_remote_address_ = false;

  setup();

  // 403 direct response when IP detection fails.
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("403", headers.getStatusValue());
      });
  std::string response_body;
  EXPECT_CALL(response_encoder_, encodeData(_, true)).WillOnce(AddBufferToString(&response_body));

  startRequest();

  EXPECT_EQ("ip detection failed", response_body);
  EXPECT_EQ(1U, stats_.named_.downstream_rq_rejected_via_ip_detection_.value());
}

TEST_F(HttpConnectionManagerImplTest, DisconnectDuringEncodeHeader) {
  setup();
  setupFilterChain(1, 0);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(/*end_stream=*/true);

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_NE(nullptr, headers.Server());
        EXPECT_EQ("envoy-server-test", headers.getServerValue());
        conn_manager_->onEvent(Network::ConnectionEvent::LocalClose);
      });
  EXPECT_CALL(*decoder_filters_[0], onStreamComplete());
  EXPECT_CALL(*decoder_filters_[0], onDestroy());

  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[0]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), true, "details");
}

TEST_F(HttpConnectionManagerImplTest, DisconnectDuringEncodeBody) {
  setup();
  setupFilterChain(1, 0);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(/*end_stream=*/true);

  EXPECT_CALL(response_encoder_, encodeHeaders(_, false))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_NE(nullptr, headers.Server());
        EXPECT_EQ("envoy-server-test", headers.getServerValue());
      });
  EXPECT_CALL(response_encoder_, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> void {
        conn_manager_->onEvent(Network::ConnectionEvent::LocalClose);
      });
  EXPECT_CALL(*decoder_filters_[0], onStreamComplete());
  EXPECT_CALL(*decoder_filters_[0], onDestroy());

  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[0]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), false, "details");
  Buffer::OwnedImpl response_body("response");
  decoder_filters_[0]->callbacks_->encodeData(response_body, true);
}

// Verify that trailers added during a data encoding continuation are not double continued.
TEST_F(HttpConnectionManagerImplTest, AddTrailersDuringdDecodingContinue) {
  InSequence s;
  setup();

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), false);

    Buffer::OwnedImpl request_body("request");
    decoder_->decodeData(request_body, true);

    return Http::okStatus();
  });

  setupFilterChain(3, 0);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[0], decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*decoder_filters_[1], decodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        decoder_filters_[1]->callbacks_->addDecodedTrailers().addCopy(LowerCaseString("hello"), 1);
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*decoder_filters_[2], decodeData(_, false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*decoder_filters_[2], decodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);

  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), true, "details");
}

// Verify that trailers added during a data decoding continuation are not double continued.
TEST_F(HttpConnectionManagerImplTest, AddTrailersDuringEncodingContinue) {
  InSequence s;
  setup();

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    return Http::okStatus();
  });

  setupFilterChain(1, 2);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);

  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        encoder_filters_[0]->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("hello"), 1);
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(response_encoder_, encodeData(_, false));
  EXPECT_CALL(response_encoder_, encodeTrailers(_));

  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), false, "details");
  Buffer::OwnedImpl response_body("response");
  decoder_filters_[0]->callbacks_->encodeData(response_body, true);
}

TEST_F(HttpConnectionManagerImplTest, DisconnectDuringEncodeTrailer) {
  setup();
  setupFilterChain(1, 0);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(/*end_stream=*/true);

  EXPECT_CALL(response_encoder_, encodeHeaders(_, false))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_NE(nullptr, headers.Server());
        EXPECT_EQ("envoy-server-test", headers.getServerValue());
      });
  EXPECT_CALL(response_encoder_, encodeData(_, false));
  EXPECT_CALL(response_encoder_, encodeTrailers(_))
      .WillOnce([&](const Http::ResponseTrailerMap&) -> void {
        conn_manager_->onEvent(Network::ConnectionEvent::LocalClose);
      });
  EXPECT_CALL(*decoder_filters_[0], onStreamComplete());
  EXPECT_CALL(*decoder_filters_[0], onDestroy());

  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[0]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), false, "details");
  Buffer::OwnedImpl response_body("response");
  decoder_filters_[0]->callbacks_->encodeData(response_body, false);
  decoder_filters_[0]->callbacks_->encodeTrailers(
      ResponseTrailerMapPtr{new TestResponseTrailerMapImpl{{"some", "trailer"}}});
}

TEST_F(HttpConnectionManagerImplTest, DirectLocalReplyCausesDisconnect) {
  initial_buffer_limit_ = 10;
  setup();
  setUpEncoderAndDecoder(false, false);
  sendRequestHeadersAndData();

  // Start the response without processing the request headers through all
  // filters.
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  decoder_filters_[0]->callbacks_->streamInfo().setResponseCodeDetails("");
  decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), false, "details");

  // Now overload the buffer with response data. The filter returns
  // StopIterationAndBuffer, which will trigger an early response.

  expectOnDestroy();
  Buffer::OwnedImpl fake_response("A long enough string to go over watermarks");
  // Fake response starts doing through the filter.
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  std::string response_body;
  // The 500 goes directly to the encoder.
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> FilterHeadersStatus {
        // Make sure this is a 500
        EXPECT_EQ("500", headers.getStatusValue());
        // Make sure Envoy standard sanitization has been applied.
        EXPECT_TRUE(headers.Date() != nullptr);
        EXPECT_EQ("response_payload_too_large",
                  decoder_filters_[0]->callbacks_->streamInfo().responseCodeDetails().value());
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(response_encoder_, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> void {
        conn_manager_->onEvent(Network::ConnectionEvent::LocalClose);
      });
  decoder_filters_[0]->callbacks_->encodeData(fake_response, false);

  EXPECT_EQ(1U, stats_.named_.rs_too_large_.value());
}

// Header validator rejects header map for HTTP/1.x protocols
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRejectHttp1) {
  setup();
  expectUhvHeaderCheck(HeaderValidator::ValidationResult(
                           HeaderValidator::ValidationResult::Action::Reject, "bad_header_map"),
                       ServerHeaderValidator::RequestHeadersTransformationResult::success());

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/something"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });
  EXPECT_CALL(response_encoder_, streamErrorOnInvalidHttpMessage()).WillRepeatedly(Return(false));

  // This test also verifies that decoder/encoder filters have onDestroy() called only once.
  auto* filter = new MockStreamFilter();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createStreamFilterFactoryCb(StreamFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });
  EXPECT_CALL(*filter, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter, onLocalReply(_));
  EXPECT_CALL(*filter, encodeHeaders(_, true));
  EXPECT_CALL(*filter, encodeComplete());
  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("400", headers.getStatusValue());
        // By default mock codec indicates HTTP/1.1 protocol which should result in closed
        // connection on error
        EXPECT_EQ("close", headers.getConnectionValue());
        EXPECT_EQ("bad_header_map",
                  filter->decoder_callbacks_->streamInfo().responseCodeDetails().value());
      });
  EXPECT_CALL(*filter, onStreamComplete());
  EXPECT_CALL(*filter, onDestroy());

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

// Header validator rejects header map for HTTP/2 protocols
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRejectHttp2) {
  codec_->protocol_ = Protocol::Http2;
  setup();
  expectUhvHeaderCheck(HeaderValidator::ValidationResult(
                           HeaderValidator::ValidationResult::Action::Reject, "bad_header_map"),
                       ServerHeaderValidator::RequestHeadersTransformationResult::success());

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/something"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("400", headers.getStatusValue());
        // For HTTP/2 protocols connection should not be closed
        EXPECT_TRUE(headers.Connection() == nullptr);
        EXPECT_EQ("bad_header_map", decoder_->streamInfo().responseCodeDetails().value());
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

// Header validator rejects gRPC request
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRejectGrpcRequest) {
  codec_->protocol_ = Protocol::Http2;
  setup();
  expectUhvHeaderCheck(HeaderValidator::ValidationResult(
                           HeaderValidator::ValidationResult::Action::Reject, "bad_header_map"),
                       ServerHeaderValidator::RequestHeadersTransformationResult::success());

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {"content-type", "application/grpc"}, // Make Envoy interpret this request as gRPC call
        {":authority", "host"},
        {":path", "/something"},
        {":method", "POST"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("200", headers.getStatusValue());
        EXPECT_EQ("13", headers.getGrpcStatusValue());
        EXPECT_EQ("bad_header_map", decoder_->streamInfo().responseCodeDetails().value());
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

// Header validator redirects
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRedirect) {
  setup();
  expectUhvHeaderCheck(
      HeaderValidator::ValidationResult::success(),
      ServerHeaderValidator::RequestHeadersTransformationResult(
          ServerHeaderValidator::RequestHeadersTransformationResult::Action::Redirect,
          "bad_header_map"));

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/something"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("307", headers.getStatusValue());
        EXPECT_EQ("/some/new/path", headers.getLocationValue());
        EXPECT_EQ("bad_header_map", decoder_->streamInfo().responseCodeDetails().value());
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

// Header validator redirects gRPC request
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRedirectGrpcRequest) {
  codec_->protocol_ = Protocol::Http2;
  setup();
  expectUhvHeaderCheck(
      HeaderValidator::ValidationResult::success(),
      ServerHeaderValidator::RequestHeadersTransformationResult(
          ServerHeaderValidator::RequestHeadersTransformationResult::Action::Redirect,
          "bad_header_map"));

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {"content-type", "application/grpc"}, // Make Envoy interpret this request as gRPC call
        {":authority", "host"},
        {":path", "/something"},
        {":method", "POST"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("200", headers.getStatusValue());
        EXPECT_EQ("13", headers.getGrpcStatusValue());
        EXPECT_EQ("bad_header_map", decoder_->streamInfo().responseCodeDetails().value());
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

// Header validator rejects trailer map before response has started
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRejectTrailersBeforeResponseHttp1) {
  codec_->protocol_ = Protocol::Http11;
  setup();
  expectUhvTrailerCheck(HeaderValidator::ValidationResult(
                            HeaderValidator::ValidationResult::Action::Reject, "bad_trailer_map"),
                        HeaderValidator::TransformationResult::success());

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/something"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), false);
    RequestTrailerMapPtr trailers{
        new TestRequestTrailerMapImpl{{"trailer1", "value1"}, {"trailer2", "value2"}}};
    decoder_->decodeTrailers(std::move(trailers));
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("400", headers.getStatusValue());
        EXPECT_EQ("bad_trailer_map", decoder_->streamInfo().responseCodeDetails().value());
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRejectTrailersBeforeResponseHttp2) {
  codec_->protocol_ = Protocol::Http2;
  setup();
  expectUhvTrailerCheck(HeaderValidator::ValidationResult(
                            HeaderValidator::ValidationResult::Action::Reject, "bad_trailer_map"),
                        HeaderValidator::TransformationResult::success(), false);

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/something"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), false);
    RequestTrailerMapPtr trailers{
        new TestRequestTrailerMapImpl{{"trailer1", "value1"}, {"trailer2", "value2"}}};
    decoder_->decodeTrailers(std::move(trailers));
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_.stream_, resetStream(_));

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

TEST_F(HttpConnectionManagerImplTest, HeaderValidatorFailTrailersTransformationBeforeResponse) {
  codec_->protocol_ = Protocol::Http11;
  setup();
  expectUhvTrailerCheck(
      HeaderValidator::ValidationResult::success(),
      HeaderValidator::TransformationResult(HeaderValidator::TransformationResult::Action::Reject,
                                            "bad_trailer_map"));

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/something"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), false);
    RequestTrailerMapPtr trailers{
        new TestRequestTrailerMapImpl{{"trailer1", "value1"}, {"trailer2", "value2"}}};
    decoder_->decodeTrailers(std::move(trailers));
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("400", headers.getStatusValue());
        EXPECT_EQ("bad_trailer_map", decoder_->streamInfo().responseCodeDetails().value());
      });

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
}

// Header validator rejects trailer map after response has started
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorRejectTrailersAfterResponse) {
  codec_->protocol_ = Protocol::Http2;
  setup();
  setupFilterChain(1, 0, 1);
  expectUhvTrailerCheck(HeaderValidator::ValidationResult(
                            HeaderValidator::ValidationResult::Action::Reject, "bad_trailer_map"),
                        HeaderValidator::TransformationResult::success());
  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillRepeatedly([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/something"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), false);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    decoder_filters_[0]->callbacks_->encodeHeaders(std::move(response_headers), false, "");

    RequestTrailerMapPtr trailers{
        new TestRequestTrailerMapImpl{{"trailer1", "value1"}, {"trailer2", "value2"}}};
    decoder_->decodeTrailers(std::move(trailers));
    data.drain(4);
    return Http::okStatus();
  });

  EXPECT_CALL(response_encoder_, encodeHeaders(_, false))
      .WillOnce([&](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("200", headers.getStatusValue());
      });

  EXPECT_CALL(response_encoder_.stream_, resetStream(_));

  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);
  EXPECT_EQ("bad_trailer_map", decoder_->streamInfo().responseCodeDetails().value());
}

// Request completes normally if header validator accepts it
TEST_F(HttpConnectionManagerImplTest, HeaderValidatorAccept) {
  setup();
  expectUhvHeaderCheck(HeaderValidator::ValidationResult::success(),
                       ServerHeaderValidator::RequestHeadersTransformationResult::success());

  // Store the basic request encoder during filter chain setup.
  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(*filter, decodeHeaders(_, true))
      .WillRepeatedly([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(*filter, setDecoderFilterCallbacks(_));

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, deferredDelete_(_));

  // When dispatch is called on the codec, we pretend to get a new stream and then fire a headers
  // only request into it. Then we respond into the filter.
  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);

    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);

    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");

    data.drain(4);
    return Http::okStatus();
  });

  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  EXPECT_EQ(1U, stats_.named_.downstream_rq_2xx_.value());
  EXPECT_EQ(1U, listener_stats_.downstream_rq_2xx_.value());
  EXPECT_EQ(1U, stats_.named_.downstream_rq_completed_.value());
  EXPECT_EQ(1U, listener_stats_.downstream_rq_completed_.value());
}

TEST_F(HttpConnectionManagerImplTest, NoProxyProtocolAdded) {
  add_proxy_protocol_connection_state_ = false;
  setup();
  Buffer::OwnedImpl fake_input("input");
  conn_manager_->createCodec(fake_input);

  startRequest(false);

  EXPECT_FALSE(decoder_->streamInfo().filterState()->hasDataWithName(
      Network::ProxyProtocolFilterState::key()));
  // Clean up.
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// Validate that deferred streams are processed with a variety of
// headers, data, metadata, and trailers arriving in the same I/O cycle
TEST_F(HttpConnectionManagerImplTest, LimitWorkPerIOCycle) {
  const int kRequestsSentPerIOCycle = 100;
  EXPECT_CALL(runtime_.snapshot_, getInteger(_, _)).WillRepeatedly(ReturnArg<1>());
  // Process 1 request per I/O cycle
  auto* deferred_request_callback = enableStreamsPerIoLimit(1);
  setup();

  // Store the basic request encoder during filter chain setup.
  std::vector<std::shared_ptr<MockStreamDecoderFilter>> decoder_filters;
  int decode_headers_call_count = 0;
  for (int i = 0; i < kRequestsSentPerIOCycle; ++i) {
    int mod5 = i % 5;
    std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

    // Each 0th request is headers only
    EXPECT_CALL(*filter, decodeHeaders(_, mod5 == 0 ? true : false))
        .WillRepeatedly([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
          ++decode_headers_call_count;
          return FilterHeadersStatus::StopIteration;
        });

    // Each 1st request is headers and data only
    // Each 2nd request is headers, data and trailers
    if (mod5 == 1 || mod5 == 2) {
      EXPECT_CALL(*filter, decodeData(_, mod5 == 1 ? true : false))
          .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
    }

    // Each 3rd request is headers and trailers (no data)
    if (mod5 == 2 || mod5 == 3) {
      EXPECT_CALL(*filter, decodeTrailers(_)).WillOnce(Return(FilterTrailersStatus::StopIteration));
    }

    // Each 4th request is headers, metadata, and data.
    if (mod5 == 4) {
      EXPECT_CALL(*filter, decodeMetadata(_)).WillOnce(Return(FilterMetadataStatus::Continue));
      EXPECT_CALL(*filter, decodeData(_, true))
          .WillOnce(Return(FilterDataStatus::StopIterationNoBuffer));
    }
    EXPECT_CALL(*filter, setDecoderFilterCallbacks(_));
    decoder_filters.push_back(std::move(filter));
  }

  uint64_t random_value = 0;
  EXPECT_CALL(random_, random()).WillRepeatedly([&random_value]() { return random_value++; });

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .Times(kRequestsSentPerIOCycle)
      .WillRepeatedly([&decoder_filters](FilterChainFactoryCallbacks& callbacks) -> bool {
        static int index = 0;
        int i = index++;
        FilterFactoryCb factory([&decoder_filters, i](FilterChainFactoryCallbacks& callbacks) {
          callbacks.addStreamDecoderFilter(decoder_filters[i]);
        });
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, deferredDelete_(_))
      .Times(kRequestsSentPerIOCycle);

  std::vector<NiceMock<MockResponseEncoder>> response_encoders(kRequestsSentPerIOCycle);
  for (auto& encoder : response_encoders) {
    EXPECT_CALL(encoder, getStream()).WillRepeatedly(ReturnRef(encoder.stream_));
  }

  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    for (int i = 0; i < kRequestsSentPerIOCycle; ++i) {
      decoder_ = &conn_manager_->newStream(response_encoders[i]);

      RequestHeaderMapPtr headers{
          new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};

      MetadataMapPtr metadata = std::make_unique<MetadataMap>();
      (*metadata)["key1"] = "value1";

      RequestTrailerMapPtr trailers{
          new TestRequestTrailerMapImpl{{"key1", "value1"}, {"key2", "value2"}}};

      Buffer::OwnedImpl data("data");

      switch (i % 5) {
      case 0:
        decoder_->decodeHeaders(std::move(headers), true);
        break;
      case 1:
        decoder_->decodeHeaders(std::move(headers), false);
        decoder_->decodeData(data, true);
        break;
      case 2:
        decoder_->decodeHeaders(std::move(headers), false);
        decoder_->decodeData(data, false);
        decoder_->decodeTrailers(std::move(trailers));
        break;
      case 3:
        decoder_->decodeHeaders(std::move(headers), false);
        decoder_->decodeTrailers(std::move(trailers));
        break;
      case 4:
        decoder_->decodeHeaders(std::move(headers), false);
        decoder_->decodeMetadata(std::move(metadata));
        decoder_->decodeData(data, true);
        break;
      }
    }

    data.drain(4);
    return Http::okStatus();
  });

  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  EXPECT_TRUE(deferred_request_callback->enabled_);
  // Only one request should go through the filter chain
  ASSERT_EQ(decode_headers_call_count, 1);

  // Let other requests to go through the filter chain. Call expectations will fail
  // if this is not the case.
  int deferred_request_count = 0;
  while (deferred_request_callback->enabled_) {
    deferred_request_callback->invokeCallback();
    ++deferred_request_count;
  }

  ASSERT_EQ(deferred_request_count, kRequestsSentPerIOCycle);

  for (auto& filter : decoder_filters) {
    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");
  }

  EXPECT_EQ(kRequestsSentPerIOCycle, stats_.named_.downstream_rq_2xx_.value());
  EXPECT_EQ(kRequestsSentPerIOCycle, listener_stats_.downstream_rq_2xx_.value());
  EXPECT_EQ(kRequestsSentPerIOCycle, stats_.named_.downstream_rq_completed_.value());
  EXPECT_EQ(kRequestsSentPerIOCycle, listener_stats_.downstream_rq_completed_.value());
}

TEST_F(HttpConnectionManagerImplTest, StreamDeferralPreservesOrder) {
  EXPECT_CALL(runtime_.snapshot_, getInteger(_, _)).WillRepeatedly(ReturnArg<1>());
  // Process 1 request per I/O cycle
  auto* deferred_request_callback = enableStreamsPerIoLimit(1);
  setup();

  std::vector<std::shared_ptr<MockStreamDecoderFilter>> encoder_filters;
  int expected_request_id = 0;
  const Http::LowerCaseString request_id_header(absl::string_view("request-id"));
  // Two requests are processed in 2 I/O reads
  const int TotalRequests = 2 * 2;
  for (int i = 0; i < TotalRequests; ++i) {
    std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

    EXPECT_CALL(*filter, decodeHeaders(_, true))
        .WillRepeatedly([&](RequestHeaderMap& headers, bool) -> FilterHeadersStatus {
          // Check that requests are decoded in expected order
          int request_id = 0;
          ASSERT(absl::SimpleAtoi(headers.get(request_id_header)[0]->value().getStringView(),
                                  &request_id));
          ASSERT(request_id == expected_request_id);
          ++expected_request_id;
          return FilterHeadersStatus::StopIteration;
        });

    EXPECT_CALL(*filter, setDecoderFilterCallbacks(_));
    encoder_filters.push_back(std::move(filter));
  }

  uint64_t random_value = 0;
  EXPECT_CALL(random_, random()).WillRepeatedly([&random_value]() { return random_value++; });

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .Times(TotalRequests)
      .WillRepeatedly([&encoder_filters](FilterChainFactoryCallbacks& callbacks) -> bool {
        static int index = 0;
        int i = index++;
        FilterFactoryCb factory([&encoder_filters, i](FilterChainFactoryCallbacks& callbacks) {
          callbacks.addStreamDecoderFilter(encoder_filters[i]);
        });
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, deferredDelete_(_)).Times(TotalRequests);

  std::vector<NiceMock<MockResponseEncoder>> response_encoders(TotalRequests);
  for (auto& encoder : response_encoders) {
    EXPECT_CALL(encoder, getStream()).WillRepeatedly(ReturnRef(encoder.stream_));
  }
  auto response_encoders_iter = response_encoders.begin();

  int request_id = 0;
  EXPECT_CALL(*codec_, dispatch(_)).WillRepeatedly([&](Buffer::Instance& data) -> Http::Status {
    // The second request should be deferred
    for (int i = 0; i < 2; ++i) {
      decoder_ = &conn_manager_->newStream(*response_encoders_iter);
      ++response_encoders_iter;

      RequestHeaderMapPtr headers{
          new TestRequestHeaderMapImpl{{":authority", "host"},
                                       {":path", "/"},
                                       {":method", "GET"},
                                       {"request-id", absl::StrCat(request_id)}}};

      ++request_id;
      decoder_->decodeHeaders(std::move(headers), true);
    }

    data.drain(4);
    return Http::okStatus();
  });

  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  EXPECT_TRUE(deferred_request_callback->enabled_);
  // Only one request should go through the filter chain
  ASSERT_EQ(expected_request_id, 1);

  // Test arrival of another request. New request is read from the socket before deferred callbacks.
  Buffer::OwnedImpl fake_input2("1234");
  conn_manager_->onData(fake_input2, false);

  // No requests from the second read should go through as there are deferred stream present
  ASSERT_EQ(expected_request_id, 1);

  // Let other requests to go through the filter chain. Call expectations will fail
  // if this is not the case.
  int deferred_request_count = 0;
  while (deferred_request_callback->enabled_) {
    deferred_request_callback->invokeCallback();
    ++deferred_request_count;
  }

  ASSERT_EQ(deferred_request_count, TotalRequests);

  for (auto& filter : encoder_filters) {
    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
    filter->callbacks_->streamInfo().setResponseCodeDetails("");
    filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");
  }

  EXPECT_EQ(TotalRequests, stats_.named_.downstream_rq_2xx_.value());
  EXPECT_EQ(TotalRequests, listener_stats_.downstream_rq_2xx_.value());
  EXPECT_EQ(TotalRequests, stats_.named_.downstream_rq_completed_.value());
  EXPECT_EQ(TotalRequests, listener_stats_.downstream_rq_completed_.value());
}

TEST_F(HttpConnectionManagerImplTest, DownstreamTimingsRecordWhenRequestHeaderProcessingIsDone) {
  setup(SetupOpts().setSsl(true).setTracing(false));

  // Set up the codec.
  Buffer::OwnedImpl fake_input("input");
  conn_manager_->createCodec(fake_input);

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    // Advance 5ms before creating the stream.
    test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(5));
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    // Advance another 15ms before decoding headers.
    test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(15));
    decoder_->decodeHeaders(std::move(headers), /*end_stream=*/false);
    return Http::okStatus();
  });

  conn_manager_->onData(fake_input, /*end_stream=*/false);

  auto request_headers_done =
      decoder_->streamInfo().downstreamTiming().lastDownstreamHeaderRxByteReceived();
  auto request_headers_done_millis = std::chrono::duration_cast<std::chrono::milliseconds>(
      request_headers_done.value() - decoder_->streamInfo().startTimeMonotonic());
  // Header processing completes 15ms after stream creation.
  EXPECT_EQ(request_headers_done_millis, std::chrono::milliseconds(15));

  // Clean up.
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// The COMMON_DURATION downstream connection time points are populated for HTTP. DS_CX_BEG reflects
// the downstream connection begin and DS_CX_END is recorded when the connection closes with an
// active stream.
TEST_F(HttpConnectionManagerImplTest, CommonDurationDownstreamConnectionTimePoints) {
  std::shared_ptr<AccessLog::MockInstance> handler(new NiceMock<AccessLog::MockInstance>());
  access_logs_ = {handler};
  setup();

  // Record the downstream connection begin before creating the stream.
  test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(5));
  const MonotonicTime connection_begin = test_time_.timeSystem().monotonicTime();
  filter_callbacks_.connection_.stream_info_.start_time_monotonic_ = connection_begin;

  std::optional<MonotonicTime> logged_connection_begin;
  std::optional<MonotonicTime> logged_connection_end;
  EXPECT_CALL(*handler, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        auto timing = stream_info.downstreamTiming();
        ASSERT_TRUE(timing.has_value());
        logged_connection_begin = timing->downstreamConnectionBegin();
        logged_connection_end = timing->downstreamConnectionEnd();
      });

  Buffer::OwnedImpl fake_input("input");
  conn_manager_->createCodec(fake_input);

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    // Create the stream 15ms after the downstream connection begin.
    test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(15));
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), /*end_stream=*/false);
    return Http::okStatus();
  });

  conn_manager_->onData(fake_input, /*end_stream=*/false);

  // DS_CX_BEG reflects the connection begin, not the later stream start.
  auto begin = decoder_->streamInfo().downstreamTiming().downstreamConnectionBegin();
  ASSERT_TRUE(begin.has_value());
  EXPECT_EQ(connection_begin, begin.value());

  // Close the connection 10ms later while the stream is active.
  test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(10));
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);

  ASSERT_TRUE(logged_connection_begin.has_value());
  EXPECT_EQ(connection_begin, logged_connection_begin.value());
  ASSERT_TRUE(logged_connection_end.has_value());
  EXPECT_EQ(test_time_.timeSystem().monotonicTime(), logged_connection_end.value());
}

// The COMMON_DURATION downstream TLS handshake time points (DS_HS_BEG/DS_HS_END) are recorded at
// connection level and copied onto each request-level stream info for access logging.
TEST_F(HttpConnectionManagerImplTest, CommonDurationDownstreamHandshakeTimePoints) {
  std::shared_ptr<AccessLog::MockInstance> handler(new NiceMock<AccessLog::MockInstance>());
  access_logs_ = {handler};
  setup();

  // The downstream TLS handshake happened at connection level, before the stream is created.
  const MonotonicTime handshake_start(std::chrono::milliseconds(5));
  const MonotonicTime handshake_complete(std::chrono::milliseconds(8));
  filter_callbacks_.connection_.stream_info_.downstream_timing_.setDownstreamHandshakeStart(
      handshake_start);
  filter_callbacks_.connection_.stream_info_.downstream_timing_.setDownstreamHandshakeComplete(
      handshake_complete);

  std::optional<MonotonicTime> logged_handshake_start;
  std::optional<MonotonicTime> logged_handshake_complete;
  EXPECT_CALL(*handler, log(_, _))
      .WillOnce([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        auto timing = stream_info.downstreamTiming();
        ASSERT_TRUE(timing.has_value());
        logged_handshake_start = timing->downstreamHandshakeStart();
        logged_handshake_complete = timing->downstreamHandshakeComplete();
      });

  Buffer::OwnedImpl fake_input("input");
  conn_manager_->createCodec(fake_input);

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), /*end_stream=*/false);
    return Http::okStatus();
  });

  conn_manager_->onData(fake_input, /*end_stream=*/false);

  // The request-level stream info reflects the connection-level handshake time points.
  auto hs_start = decoder_->streamInfo().downstreamTiming().downstreamHandshakeStart();
  ASSERT_TRUE(hs_start.has_value());
  EXPECT_EQ(handshake_start, hs_start.value());
  auto hs_complete = decoder_->streamInfo().downstreamTiming().downstreamHandshakeComplete();
  ASSERT_TRUE(hs_complete.has_value());
  EXPECT_EQ(handshake_complete, hs_complete.value());

  // Close the connection so the access logger runs.
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);

  ASSERT_TRUE(logged_handshake_start.has_value());
  EXPECT_EQ(handshake_start, logged_handshake_start.value());
  ASSERT_TRUE(logged_handshake_complete.has_value());
  EXPECT_EQ(handshake_complete, logged_handshake_complete.value());
}

// The COMMON_DURATION downstream connection time points are shared by all streams on a connection.
// Every concurrent stream reports the same DS_CX_BEG, and every stream active when the connection
// closes records DS_CX_END.
TEST_F(HttpConnectionManagerImplTest, CommonDurationDownstreamConnectionTimePointsMultipleStreams) {
  std::shared_ptr<AccessLog::MockInstance> handler(new NiceMock<AccessLog::MockInstance>());
  access_logs_ = {handler};
  setup();

  // Record the downstream connection begin before creating any streams.
  test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(5));
  const MonotonicTime connection_begin = test_time_.timeSystem().monotonicTime();
  filter_callbacks_.connection_.stream_info_.start_time_monotonic_ = connection_begin;

  std::vector<std::optional<MonotonicTime>> logged_connection_ends;
  EXPECT_CALL(*handler, log(_, _))
      .Times(2)
      .WillRepeatedly([&](const Formatter::Context&, const StreamInfo::StreamInfo& stream_info) {
        auto timing = stream_info.downstreamTiming();
        ASSERT_TRUE(timing.has_value());
        logged_connection_ends.push_back(timing->downstreamConnectionEnd());
      });

  std::vector<NiceMock<MockResponseEncoder>> response_encoders(2);
  for (auto& encoder : response_encoders) {
    EXPECT_CALL(encoder, getStream()).WillRepeatedly(ReturnRef(encoder.stream_));
  }

  std::vector<RequestDecoder*> decoders;
  Buffer::OwnedImpl fake_input("input");
  conn_manager_->createCodec(fake_input);

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    // Create both streams 15ms after the downstream connection begin.
    test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(15));
    for (auto& encoder : response_encoders) {
      RequestDecoder* decoder = &conn_manager_->newStream(encoder);
      RequestHeaderMapPtr headers{
          new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
      decoder->decodeHeaders(std::move(headers), /*end_stream=*/false);
      decoders.push_back(decoder);
    }
    return Http::okStatus();
  });

  conn_manager_->onData(fake_input, /*end_stream=*/false);

  // Both streams share the same DS_CX_BEG, reflecting the single downstream connection begin.
  for (RequestDecoder* decoder : decoders) {
    auto begin = decoder->streamInfo().downstreamTiming().downstreamConnectionBegin();
    ASSERT_TRUE(begin.has_value());
    EXPECT_EQ(connection_begin, begin.value());
  }

  // Close the connection 10ms later while both streams are active.
  test_time_.timeSystem().advanceTimeWait(std::chrono::milliseconds(10));
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);

  // Both active streams record DS_CX_END at the connection close.
  ASSERT_EQ(2, logged_connection_ends.size());
  for (const auto& end : logged_connection_ends) {
    ASSERT_TRUE(end.has_value());
    EXPECT_EQ(test_time_.timeSystem().monotonicTime(), end.value());
  }
}

TEST_F(HttpConnectionManagerImplTest, PassMatchUpstreamSchemeHintToStreamInfo) {
  setup(SetupOpts().setTracing(false));
  scheme_match_upstream_ = true;

  // Store the basic request encoder during filter chain setup.
  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(*filter, decodeHeaders(_, true))
      .WillOnce([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        EXPECT_TRUE(filter->callbacks_->streamInfo().shouldSchemeMatchUpstream());
        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(*filter, setDecoderFilterCallbacks(_));

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, deferredDelete_(_));

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);

    // Send request to be passed on through filter chain to check that
    // filters have the correct hint passed through the callbacks
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    return Http::okStatus();
  });

  // Kick off the incoming data.
  Buffer::OwnedImpl fake_input{};
  conn_manager_->onData(fake_input, false);

  // Clean up.
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

// Validate that incomplete request is terminated when a non terminal filter
// initiates encoding of the response (i.e. the cache filter).
// This only works when independent half-close mode is DISABLED.
TEST_F(HttpConnectionManagerImplTest, EncodingByNonTerminalFilter) {
  setup();
  constexpr int total_filters = 3;
  constexpr int ecoder_filter_index = 1;
  setupFilterChain(total_filters, total_filters);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  // Kick off the incomplete request (end_stream == false).
  startRequest(false);

  // For encode direction
  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  // Second decoder filter (there are 3 in total) initiates encoding
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeHeaders(std::move(response_headers),
                                                                   false, "details");

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  // verify that after the end_stream is observed by the last encoder filter the request is
  // completed.
  expectOnDestroy();

  // Second decoder filter then completes encoding with data
  Buffer::OwnedImpl fake_response("world");
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeData(fake_response, true);
}

// Validate that when independent half-close is enabled, encoding end_stream by a
// non-final filter ends the request iff the filter that initiated encoding of the end_stream has
// already observed the request end_stream.
TEST_F(HttpConnectionManagerImplTest, EncodingByNonTerminalFilterWithIndependentHalfClose) {
  setup();
  constexpr int total_filters = 3;
  constexpr int ecoder_filter_index = 1;
  setupFilterChain(total_filters, total_filters);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, true))
      .WillOnce(Invoke([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        decoder_filters_[0]->callbacks_->downstreamCallbacks()->enableHalfClose();
        return FilterHeadersStatus::Continue;
      }));
  EXPECT_CALL(*decoder_filters_[0], decodeComplete());
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*decoder_filters_[1], decodeComplete());

  // Send complete request.
  startRequest(true);

  // For encode direction
  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  // Second decoder filter (there are 3 in total) initiates encoding
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeHeaders(std::move(response_headers),
                                                                   false, "details");

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  // Verify that after the end_stream is observed by the last encoder filter the request is
  // completed. even though the request end_stream never reached the terminal filter, but was
  // observed by the filter that has initiated encoding.
  expectOnDestroy();

  // Second decoder filter then completes encoding with data
  Buffer::OwnedImpl fake_response("world");
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeData(fake_response, true);
}

// Validate that when independent half-close is enabled, encoding end_stream by a
// non-final filter with incomplete request causes the request to be reset.
// Only the terminal filter (router) is allowed to half-close upstream response before the
// downstream request.
TEST_F(HttpConnectionManagerImplTest, DecodingByNonTerminalEncoderFilterWithIndependentHalfClose) {
  setup();
  constexpr int total_filters = 3;
  constexpr int ecoder_filter_index = 1;
  setupFilterChain(total_filters, total_filters);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Invoke([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        decoder_filters_[0]->callbacks_->downstreamCallbacks()->enableHalfClose();
        return FilterHeadersStatus::Continue;
      }));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  // Send incomplete request.
  startRequest(false);

  // For encode direction
  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  // Second decoder filter (there are 3 in total) initiates encoding
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeHeaders(std::move(response_headers),
                                                                   false, "details");

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());

  expectOnDestroy();

  // Second decoder filter then completes encoding with data
  Buffer::OwnedImpl fake_response("world");
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeData(fake_response, true);
}

// Validate that when independent half-close is enabled, encoding end_stream by a
// non-final filter with incomplete request makes the encoding filter the terminal filter.
// In this case decoding end_stream from the client only reaches the filter that encoded the
// end_stream after which the request is completed.
TEST_F(HttpConnectionManagerImplTest, DecodingWithAddedTrailersByNonTerminalEncoderFilter) {
  setup();
  constexpr int total_filters = 3;
  constexpr int ecoder_filter_index = 1;
  setupFilterChain(total_filters, total_filters);

  EXPECT_CALL(*decoder_filters_[0], decodeHeaders(_, false))
      .WillOnce(Invoke([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        decoder_filters_[0]->callbacks_->downstreamCallbacks()->enableHalfClose();
        return FilterHeadersStatus::Continue;
      }));
  EXPECT_CALL(*decoder_filters_[1], decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));

  // Send incomplete request.
  startRequest(false);

  // For encode direction
  EXPECT_CALL(*encoder_filters_[2], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));

  // Second decoder filter (there are 3 in total) initiates encoding
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeHeaders(std::move(response_headers),
                                                                   false, "details");

  EXPECT_CALL(*encoder_filters_[2], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[2], encodeComplete());
  EXPECT_CALL(*encoder_filters_[1], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[1], encodeComplete());
  EXPECT_CALL(*encoder_filters_[0], encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*encoder_filters_[0], encodeComplete());
  expectOnDestroy();

  // Second decoder filter then completes encoding with data
  Buffer::OwnedImpl fake_response("world");
  decoder_filters_[ecoder_filter_index]->callbacks_->encodeData(fake_response, true);
}

TEST_F(HttpConnectionManagerImplTest, TestRefreshRouteClusterWithoutRouteCache) {
  setup();

  MockStreamDecoderFilter* filter = new NiceMock<MockStreamDecoderFilter>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  EXPECT_CALL(*route_config_provider_.route_config_, route(_, _, _, _))
      .WillOnce(Return(Router::VirtualHostRoute{}));

  EXPECT_CALL(*filter, decodeHeaders(_, true))
      .WillOnce([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        // This will be noop because no cached route.
        filter->callbacks_->downstreamCallbacks()->refreshRouteCluster();

        // The virtual host and the route will be stored in the stream info.
        EXPECT_FALSE(filter->callbacks_->streamInfo().virtualHost().has_value());
        EXPECT_FALSE(filter->callbacks_->streamInfo().route().has_value());

        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    return Http::okStatus();
  });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);

  // Clean up.
  expectOnDestroy();
  filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
}

TEST_F(HttpConnectionManagerImplTest, TestRefreshRouteCluster) {
  setup();

  cluster_manager_.initializeThreadLocalClusters({"fake_cluster, cluster_after_refresh"});

  MockStreamDecoderFilter* filter = new NiceMock<MockStreamDecoderFilter>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });

  auto mock_route_0 = std::make_shared<NiceMock<Router::MockRoute>>();
  EXPECT_CALL(*route_config_provider_.route_config_, route(_, _, _, _))
      .WillOnce(Return(Router::VirtualHostRoute{mock_route_0->virtual_host_, mock_route_0}));

  EXPECT_CALL(*filter, decodeHeaders(_, true))
      .WillOnce([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        // Now we refresh the cluster by the downstream callbacks
        EXPECT_CALL(mock_route_0->route_entry_, refreshRouteCluster(_, _))
            .WillOnce([&](const RequestHeaderMap&, const StreamInfo::StreamInfo&) {
              mock_route_0->route_entry_.cluster_name_ = "cluster_after_refrsh";
            });
        EXPECT_CALL(cluster_manager_, getThreadLocalCluster("cluster_after_refrsh"));

        // The virtual host and the route will be stored in the stream info.
        EXPECT_EQ(filter->callbacks_->streamInfo().virtualHost().ptr(),
                  mock_route_0->virtual_host_.get());
        EXPECT_EQ(filter->callbacks_->streamInfo().route().ptr(), mock_route_0.get());

        filter->callbacks_->downstreamCallbacks()->refreshRouteCluster();
        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance&) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    decoder_->decodeHeaders(std::move(headers), true);
    return Http::okStatus();
  });

  Buffer::OwnedImpl fake_input;
  conn_manager_->onData(fake_input, false);

  ResponseHeaderMapPtr response_headers{
      new TestResponseHeaderMapImpl{{":status", "200"}, {"content-length", "2"}}};

  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  filter->callbacks_->streamInfo().setResponseCodeDetails("");
  filter->callbacks_->encodeHeaders(std::move(response_headers), false, "details");

  // It also not allowed to update the cluster after the response headers is sent.
  EXPECT_ENVOY_BUG(
      {
        EXPECT_CALL(mock_route_0->route_entry_, refreshRouteCluster(_, _)).Times(0);
        filter->callbacks_->downstreamCallbacks()->refreshRouteCluster();
      },
      "Should never try to refresh or clear the route cache when it is blocked!");

  EXPECT_CALL(response_encoder_, encodeData(_, true));
  expectOnDestroy();

  Buffer::OwnedImpl response_data("ok");
  filter->callbacks_->encodeData(response_data, true);
}

// A connection that never received any data has no codec. When the drain sequence it was notified
// of is about to end it is closed directly, as there is no peer to drain gracefully.
TEST_F(HttpConnectionManagerImplTest, ProactiveDrainNoCodec) {
  // Not used in the test.
  delete codec_;
  ON_CALL(factory_context_.server_factory_context_.options_, drainTime())
      .WillByDefault(Return(std::chrono::seconds(600)));
  setup();

  Event::MockTimer* proactive_drain_timer = setUpTimer();
  EXPECT_CALL(*proactive_drain_timer, enableTimer(_, _));
  filter_callbacks_.connection_.raiseConnectionDrain(Network::ConnectionDrainEvent{
      factory_context_.server_factory_context_.timeSource().monotonicTime(),
      Server::DrainStrategy::Gradual});

  EXPECT_CALL(filter_callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite, _));
  EXPECT_CALL(*proactive_drain_timer, disableTimer());
  proactive_drain_timer->invokeCallback();

  EXPECT_EQ(1U, stats_.named_.downstream_cx_drain_close_.value());
}

// A connection that is idle when the drain sequence is about to end sends no response to make the
// drain-close decision on. It runs the drain sequence on its own and is closed once that completes.
TEST_F(HttpConnectionManagerImplTest, ProactiveDrainIdleConnection) {
  ON_CALL(factory_context_.server_factory_context_.options_, drainTime())
      .WillByDefault(Return(std::chrono::seconds(600)));
  setup();

  Event::MockTimer* proactive_drain_timer = setUpTimer();
  EXPECT_CALL(*proactive_drain_timer, enableTimer(_, _));
  filter_callbacks_.connection_.raiseConnectionDrain(Network::ConnectionDrainEvent{
      factory_context_.server_factory_context_.timeSource().monotonicTime(),
      Server::DrainStrategy::Gradual});

  MockStreamDecoderFilter* filter = new NiceMock<MockStreamDecoderFilter>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });
  EXPECT_CALL(*filter, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(true);

  // The response is sent at the very start of the drain window, so it does not drain the
  // connection.
  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(nullptr, headers.Connection());
      });
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  filter->callbacks_->streamInfo().setResponseCodeDetails("");
  filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");
  response_encoder_.stream_.codec_callbacks_->onCodecEncodeComplete();
  EXPECT_EQ(0U, stats_.named_.downstream_cx_drain_close_.value());

  Event::MockTimer* drain_timer = setUpTimer();
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_CALL(*codec_, shutdownNotice());
  proactive_drain_timer->invokeCallback();
  EXPECT_EQ(1U, stats_.named_.downstream_cx_drain_close_.value());

  EXPECT_CALL(*codec_, goAway());
  EXPECT_CALL(filter_callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite, _));
  EXPECT_CALL(*proactive_drain_timer, disableTimer());
  EXPECT_CALL(*drain_timer, disableTimer());
  drain_timer->invokeCallback();
}

// An ordinary request that is still in flight when the connection is proactively drained is left
// to complete: only the drain sequence runs, and the connection closes with the response.
TEST_F(HttpConnectionManagerImplTest, ProactiveDrainLeavesActiveRequest) {
  ON_CALL(factory_context_.server_factory_context_.options_, drainTime())
      .WillByDefault(Return(std::chrono::seconds(600)));
  setup();

  Event::MockTimer* proactive_drain_timer = setUpTimer();
  EXPECT_CALL(*proactive_drain_timer, enableTimer(_, _));
  filter_callbacks_.connection_.raiseConnectionDrain(Network::ConnectionDrainEvent{
      factory_context_.server_factory_context_.timeSource().monotonicTime(),
      Server::DrainStrategy::Gradual});

  MockStreamDecoderFilter* filter = new NiceMock<MockStreamDecoderFilter>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr{filter});
        callbacks.setFilterConfigName("");
        factory(callbacks);
        return true;
      });
  EXPECT_CALL(*filter, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::StopIteration));
  startRequest(true);

  Event::MockTimer* drain_timer = setUpTimer();
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_CALL(*codec_, shutdownNotice());
  proactive_drain_timer->invokeCallback();

  // The drain sequence completes while the request is still active. The request is not reset and
  // the connection stays open.
  EXPECT_CALL(*codec_, goAway());
  EXPECT_CALL(response_encoder_.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(filter_callbacks_.connection_, close(_, _)).Times(0);
  drain_timer->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(&response_encoder_.stream_);
  testing::Mock::VerifyAndClearExpectations(&filter_callbacks_.connection_);

  EXPECT_CALL(response_encoder_, encodeHeaders(_, true))
      .WillOnce([](const ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ("close", headers.getConnectionValue());
      });
  EXPECT_CALL(filter_callbacks_.connection_, close(_, _));
  EXPECT_CALL(*proactive_drain_timer, disableTimer());
  EXPECT_CALL(*drain_timer, disableTimer());
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  filter->callbacks_->streamInfo().setResponseCodeDetails("");
  filter->callbacks_->encodeHeaders(std::move(response_headers), true, "details");
  response_encoder_.stream_.codec_callbacks_->onCodecEncodeComplete();
}

// An upgraded stream sends no further response and cannot be told to go away. On HTTP/1 its
// connection is already closing, as it cannot be reused, so the stream is reset as soon as the
// connection is proactively drained instead of being left until the listener is torn down.
TEST_F(HttpConnectionManagerImplTest, ProactiveDrainResetsUpgradedStream) {
  ON_CALL(factory_context_.server_factory_context_.options_, drainTime())
      .WillByDefault(Return(std::chrono::seconds(600)));
  setup(SetupOpts().setTracing(false));

  Event::MockTimer* proactive_drain_timer = setUpTimer();
  EXPECT_CALL(*proactive_drain_timer, enableTimer(_, _));
  filter_callbacks_.connection_.raiseConnectionDrain(Network::ConnectionDrainEvent{
      factory_context_.server_factory_context_.timeSource().monotonicTime(),
      Server::DrainStrategy::Gradual});

  // Establish an upgraded stream. The response is sent at the very start of the drain window, so
  // it does not drain the connection.
  auto* filter = new NiceMock<MockStreamFilter>();
  EXPECT_CALL(*filter, decodeHeaders(_, false))
      .WillRepeatedly(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter, encodeHeaders(_, false))
      .WillRepeatedly(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_factory_, createUpgradeFilterChain(_, _, _))
      .WillRepeatedly([&](absl::string_view, const Http::FilterChainFactory::UpgradeMap*,
                          FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamFilter(StreamFilterSharedPtr{filter});
        return true;
      });
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{{":authority", "host"},
                                                             {":method", "GET"},
                                                             {":path", "/"},
                                                             {"connection", "Upgrade"},
                                                             {"upgrade", "foo"}}};
    decoder_->decodeHeaders(std::move(headers), false);

    filter->decoder_callbacks_->streamInfo().setResponseCodeDetails("");
    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{
        {":status", "101"}, {"Connection", "upgrade"}, {"upgrade", "foo"}}};
    filter->decoder_callbacks_->encodeHeaders(std::move(response_headers), false, "details");

    data.drain(4);
    return Http::okStatus();
  });
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  EXPECT_CALL(response_encoder_.stream_, resetStream(StreamResetReason::LocalReset));
  EXPECT_CALL(*filter, onStreamComplete());
  EXPECT_CALL(*filter, onDestroy());
  EXPECT_CALL(filter_callbacks_.connection_, close(_, _));
  EXPECT_CALL(*proactive_drain_timer, disableTimer());
  proactive_drain_timer->invokeCallback();

  EXPECT_EQ(1U, stats_.named_.downstream_cx_drain_close_.value());
  EXPECT_EQ(1U, stats_.named_.downstream_rq_tx_reset_.value());
}

// On HTTP/2 the connection of an upgraded stream is first drained gracefully, and the stream is
// reset once the drain sequence completes.
TEST_F(HttpConnectionManagerImplTest, ProactiveDrainResetsUpgradedStreamAfterDrainTimeoutHttp2) {
  codec_->protocol_ = Protocol::Http2;
  ON_CALL(factory_context_.server_factory_context_.options_, drainTime())
      .WillByDefault(Return(std::chrono::seconds(600)));
  setup(SetupOpts().setTracing(false));

  Event::MockTimer* proactive_drain_timer = setUpTimer();
  EXPECT_CALL(*proactive_drain_timer, enableTimer(_, _));
  filter_callbacks_.connection_.raiseConnectionDrain(Network::ConnectionDrainEvent{
      factory_context_.server_factory_context_.timeSource().monotonicTime(),
      Server::DrainStrategy::Gradual});

  // Establish an upgraded stream. The response is sent at the very start of the drain window, so
  // it does not drain the connection.
  auto* filter = new NiceMock<MockStreamFilter>();
  EXPECT_CALL(*filter, decodeHeaders(_, false))
      .WillRepeatedly(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter, encodeHeaders(_, false))
      .WillRepeatedly(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_factory_, createUpgradeFilterChain(_, _, _))
      .WillRepeatedly([&](absl::string_view, const Http::FilterChainFactory::UpgradeMap*,
                          FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamFilter(StreamFilterSharedPtr{filter});
        return true;
      });
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{{":authority", "host"},
                                                             {":method", "GET"},
                                                             {":path", "/"},
                                                             {"connection", "Upgrade"},
                                                             {"upgrade", "foo"}}};
    decoder_->decodeHeaders(std::move(headers), false);

    filter->decoder_callbacks_->streamInfo().setResponseCodeDetails("");
    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{
        {":status", "101"}, {"Connection", "upgrade"}, {"upgrade", "foo"}}};
    filter->decoder_callbacks_->encodeHeaders(std::move(response_headers), false, "details");

    data.drain(4);
    return Http::okStatus();
  });
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  Event::MockTimer* drain_timer = setUpTimer();
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_CALL(*codec_, shutdownNotice());
  proactive_drain_timer->invokeCallback();
  EXPECT_EQ(1U, stats_.named_.downstream_cx_drain_close_.value());

  EXPECT_CALL(*codec_, goAway());
  EXPECT_CALL(response_encoder_.stream_, resetStream(StreamResetReason::LocalReset));
  EXPECT_CALL(*filter, onStreamComplete());
  EXPECT_CALL(*filter, onDestroy());
  EXPECT_CALL(filter_callbacks_.connection_, close(_, _));
  EXPECT_CALL(*proactive_drain_timer, disableTimer());
  EXPECT_CALL(*drain_timer, disableTimer());
  drain_timer->invokeCallback();

  EXPECT_EQ(1U, stats_.named_.downstream_rq_tx_reset_.value());
}

// A connection drained by a response (here right away, with the Immediate strategy) keeps its
// upgraded stream when that drain sequence completes: the stream is only reset when the end of the
// drain window is near, i.e. when the connection is drained proactively as well.
TEST_F(HttpConnectionManagerImplTest, ResponseDrainKeepsUpgradedStreamHttp2) {
  codec_->protocol_ = Protocol::Http2;
  ON_CALL(factory_context_.server_factory_context_.options_, drainTime())
      .WillByDefault(Return(std::chrono::seconds(600)));
  setup(SetupOpts().setTracing(false));

  Event::MockTimer* proactive_drain_timer = setUpTimer();
  EXPECT_CALL(*proactive_drain_timer, enableTimer(_, _));
  filter_callbacks_.connection_.raiseConnectionDrain(Network::ConnectionDrainEvent{
      factory_context_.server_factory_context_.timeSource().monotonicTime(),
      Server::DrainStrategy::Immediate});

  // Establish an upgraded stream. The response drains the connection right away.
  Event::MockTimer* drain_timer = setUpTimer();
  EXPECT_CALL(*drain_timer, enableTimer(_, _));
  EXPECT_CALL(*codec_, shutdownNotice());
  auto* filter = new NiceMock<MockStreamFilter>();
  EXPECT_CALL(*filter, decodeHeaders(_, false))
      .WillRepeatedly(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter, encodeHeaders(_, false))
      .WillRepeatedly(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_factory_, createUpgradeFilterChain(_, _, _))
      .WillRepeatedly([&](absl::string_view, const Http::FilterChainFactory::UpgradeMap*,
                          FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamFilter(StreamFilterSharedPtr{filter});
        return true;
      });
  EXPECT_CALL(response_encoder_, encodeHeaders(_, false));
  EXPECT_CALL(*codec_, dispatch(_)).WillOnce([&](Buffer::Instance& data) -> Http::Status {
    decoder_ = &conn_manager_->newStream(response_encoder_);
    RequestHeaderMapPtr headers{new TestRequestHeaderMapImpl{{":authority", "host"},
                                                             {":method", "GET"},
                                                             {":path", "/"},
                                                             {"connection", "Upgrade"},
                                                             {"upgrade", "foo"}}};
    decoder_->decodeHeaders(std::move(headers), false);

    filter->decoder_callbacks_->streamInfo().setResponseCodeDetails("");
    ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{
        {":status", "101"}, {"Connection", "upgrade"}, {"upgrade", "foo"}}};
    filter->decoder_callbacks_->encodeHeaders(std::move(response_headers), false, "details");

    data.drain(4);
    return Http::okStatus();
  });
  Buffer::OwnedImpl fake_input("1234");
  conn_manager_->onData(fake_input, false);

  EXPECT_EQ(1U, stats_.named_.downstream_cx_drain_close_.value());

  // The drain sequence completes with the upgraded stream still active: it is not reset.
  EXPECT_CALL(*codec_, goAway());
  EXPECT_CALL(response_encoder_.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(filter_callbacks_.connection_, close(_, _)).Times(0);
  drain_timer->invokeCallback();
  testing::Mock::VerifyAndClearExpectations(&response_encoder_.stream_);
  testing::Mock::VerifyAndClearExpectations(&filter_callbacks_.connection_);

  // Only the proactive drain resets it.
  EXPECT_CALL(response_encoder_.stream_, resetStream(StreamResetReason::LocalReset));
  EXPECT_CALL(*filter, onStreamComplete());
  EXPECT_CALL(*filter, onDestroy());
  EXPECT_CALL(filter_callbacks_.connection_, close(_, _));
  EXPECT_CALL(*proactive_drain_timer, disableTimer());
  EXPECT_CALL(*drain_timer, disableTimer());
  proactive_drain_timer->invokeCallback();

  EXPECT_EQ(1U, stats_.named_.downstream_rq_tx_reset_.value());
}

// With the connection-level drain path disabled the drain notification is only recorded and the
// connection is not proactively drained.
TEST_F(HttpConnectionManagerImplTest, NoProactiveDrainOnLegacyDrainPath) {
  // Not used in the test.
  delete codec_;
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  setup();

  EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, createTimer_(_)).Times(0);
  filter_callbacks_.connection_.raiseConnectionDrain(
      Network::ConnectionDrainEvent{{}, Server::DrainStrategy::Gradual});
}

// A connection notified of the drain once the proactive window has already opened was accepted
// while the listener was draining. It is not drained proactively, as that could close it before its
// first request has been read; its first response drains it instead.
TEST_F(HttpConnectionManagerImplTest, NoProactiveDrainForConnectionAcceptedLate) {
  // Not used in the test.
  delete codec_;
  ON_CALL(factory_context_.server_factory_context_.options_, drainTime())
      .WillByDefault(Return(std::chrono::seconds(600)));
  setup();

  EXPECT_CALL(filter_callbacks_.connection_.dispatcher_, createTimer_(_)).Times(0);
  filter_callbacks_.connection_.raiseConnectionDrain(Network::ConnectionDrainEvent{
      factory_context_.server_factory_context_.timeSource().monotonicTime() -
          std::chrono::seconds(500),
      Server::DrainStrategy::Gradual});
}

} // namespace Http
} // namespace Envoy
