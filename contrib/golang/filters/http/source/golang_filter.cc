#include "contrib/golang/filters/http/source/golang_filter.h"

#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/http/codes.h"
#include "envoy/router/string_accessor.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/base64.h"
#include "source/common/common/enum_to_int.h"
#include "source/common/common/lock_guard.h"
#include "source/common/common/utility.h"
#include "source/common/grpc/common.h"
#include "source/common/grpc/context_impl.h"
#include "source/common/grpc/status.h"
#include "source/common/http/headers.h"
#include "source/common/http/http1/codec_impl.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/filters/common/expr/context.h"

#include "eval/public/cel_value.h"
#include "eval/public/containers/field_access.h"
#include "eval/public/containers/field_backed_list_impl.h"
#include "eval/public/containers/field_backed_map_impl.h"
#include "eval/public/structs/cel_proto_wrapper.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Golang {

Http::LocalErrorStatus Filter::onLocalReply(const LocalReplyData& data) {
  ASSERT(isThreadSafe());
  ENVOY_LOG(debug, "golang filter onLocalReply, decoding state: {}, encoding state: {}, code: {}",
            decoding_state_.stateStr(), encoding_state_.stateStr(), int(data.code_));

  return Http::LocalErrorStatus::Continue;
}

Http::FilterHeadersStatus Filter::decodeHeaders(Http::RequestHeaderMap& headers, bool end_stream) {
  ProcessorState& state = decoding_state_;

  ENVOY_LOG(debug, "golang filter decodeHeaders, decoding state: {}, end_stream: {}",
            state.stateStr(), end_stream);

  request_headers_ = &headers;

  state.setEndStream(end_stream);

  bool done = doHeaders(state, headers, end_stream);

  return done ? Http::FilterHeadersStatus::Continue : Http::FilterHeadersStatus::StopIteration;
}

Http::FilterDataStatus Filter::decodeData(Buffer::Instance& data, bool end_stream) {
  ProcessorState& state = decoding_state_;
  ENVOY_LOG(debug, "golang filter decodeData, decoding state: {}, data length: {}, end_stream: {}",
            state.stateStr(), data.length(), end_stream);

  state.setEndStream(end_stream);

  bool done = doData(state, data, end_stream);

  if (done) {
    state.doDataList.moveOut(data);
    return Http::FilterDataStatus::Continue;
  }

  return Http::FilterDataStatus::StopIterationNoBuffer;
}

Http::FilterTrailersStatus Filter::decodeTrailers(Http::RequestTrailerMap& trailers) {
  ProcessorState& state = decoding_state_;
  ENVOY_LOG(debug, "golang filter decodeTrailers, decoding state: {}", state.stateStr());

  request_trailers_ = &trailers;

  bool done = doTrailer(state, trailers);

  return done ? Http::FilterTrailersStatus::Continue : Http::FilterTrailersStatus::StopIteration;
}

Http::FilterHeadersStatus Filter::encodeHeaders(Http::ResponseHeaderMap& headers, bool end_stream) {
  ProcessorState& state = encoding_state_;
  ENVOY_LOG(debug, "golang filter encodeHeaders, encoding state: {}, end_stream: {}",
            state.stateStr(), end_stream);

  state.setEndStream(end_stream);
  activation_response_headers_ = dynamic_cast<const Http::ResponseHeaderMap*>(&headers);

  // NP: may enter encodeHeaders in any state,
  // since other filters or filtermanager could call encodeHeaders or sendLocalReply in any
  // time. eg. filtermanager may invoke sendLocalReply, when scheme is invalid, with "Sending
  // local reply with details // http1.invalid_scheme" details. This means DecodeXXX & EncodeXXX
  // may run concurrently in Golang side.

  bool done = doHeaders(encoding_state_, headers, end_stream);

  return done ? Http::FilterHeadersStatus::Continue : Http::FilterHeadersStatus::StopIteration;
}

Http::FilterDataStatus Filter::encodeData(Buffer::Instance& data, bool end_stream) {
  ProcessorState& state = encoding_state_;
  ENVOY_LOG(debug, "golang filter encodeData, encoding state: {}, data length: {}, end_stream: {}",
            state.stateStr(), data.length(), end_stream);

  state.setEndStream(end_stream);

  bool done = doData(state, data, end_stream);

  if (done) {
    state.doDataList.moveOut(data);
    return Http::FilterDataStatus::Continue;
  }

  return Http::FilterDataStatus::StopIterationNoBuffer;
}

Http::FilterTrailersStatus Filter::encodeTrailers(Http::ResponseTrailerMap& trailers) {
  ProcessorState& state = encoding_state_;
  ENVOY_LOG(debug, "golang filter encodeTrailers, encoding state: {}", state.stateStr());

  activation_response_trailers_ = dynamic_cast<const Http::ResponseTrailerMap*>(&trailers);

  bool done = doTrailer(encoding_state_, trailers);

  return done ? Http::FilterTrailersStatus::Continue : Http::FilterTrailersStatus::StopIteration;
}

void Filter::onStreamComplete() {
  if (bypass_go_) {
    return;
  }
  // We reuse the same flag for both onStreamComplete & log to save the space,
  // since they are exclusive and serve for the access log purpose.
  req_->is_golang_processing_log = 1;
  dynamic_lib_->envoyGoFilterOnHttpStreamComplete(req_);
  req_->is_golang_processing_log = 0;
}

void Filter::onDestroy() {
  ENVOY_LOG(debug, "golang filter on destroy");

  // initRequest haven't be called yet, which mean haven't called into Go.
  if (req_->configId == 0) {
    // should release the req object, since stream reset may happen before calling into Go side,
    // which means no GC finalizer will be invoked to release this C++ object.
    delete req_;
    return;
  }

  // Acquire mutex_ so any off-thread CAPI caller currently dereferencing an Envoy-stream-owned
  // object (HeaderMap / TrailerMap / StreamInfo via getHeader, copyHeaders, copyTrailers,
  // getIntegerValue) finishes before this worker thread can return into destroyFilters() and let
  // the event loop process the deferred-delete that frees the underlying stream. The flag itself
  // is std::atomic so unrelated CAPI methods can observe destruction lock-free; this lock only
  // exists to provide the worker-stall fence. See has_destroyed_ comment in golang_filter.h.
  bool already_destroyed;
  {
    Thread::LockGuard lock(mutex_);
    already_destroyed = has_destroyed_.exchange(true, std::memory_order_acq_rel);
  }
  if (already_destroyed) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return;
  }

  auto reason = (decoding_state_.isProcessingInGo() || encoding_state_.isProcessingInGo())
                    ? DestroyReason::Terminate
                    : DestroyReason::Normal;

  dynamic_lib_->envoyGoFilterOnHttpDestroy(req_, int(reason));
}

// access_log is executed before the log of the stream filter
void Filter::log(const Formatter::Context& log_context, const StreamInfo::StreamInfo&) {
  if (bypass_go_) {
    return;
  }
  uint64_t req_header_num = 0;
  uint64_t req_header_bytes = 0;
  uint64_t req_trailer_num = 0;
  uint64_t req_trailer_bytes = 0;
  uint64_t resp_header_num = 0;
  uint64_t resp_header_bytes = 0;
  uint64_t resp_trailer_num = 0;
  uint64_t resp_trailer_bytes = 0;

  auto decoding_state = dynamic_cast<processState*>(&decoding_state_);
  auto encoding_state = dynamic_cast<processState*>(&encoding_state_);

  // `log` may be called multiple times with different log type
  switch (log_context.accessLogType()) {
  case Envoy::AccessLog::AccessLogType::DownstreamStart:
  case Envoy::AccessLog::AccessLogType::DownstreamPeriodic:
  case Envoy::AccessLog::AccessLogType::DownstreamEnd:
    // log called by AccessLogDownstreamStart will happen before doHeaders
    initRequest();
    // decodeHeaders() is also skipped when an earlier filter sends a local reply.
    if (request_headers_ == nullptr) {
      request_headers_ = const_cast<Http::RequestHeaderMap*>(log_context.requestHeaders().ptr());
    }

    if (request_headers_ != nullptr) {
      req_header_num = request_headers_->size();
      req_header_bytes = request_headers_->byteSize();
      decoding_state_.headers = request_headers_;
    }

    if (request_trailers_ != nullptr) {
      req_trailer_num = request_trailers_->size();
      req_trailer_bytes = request_trailers_->byteSize();
      decoding_state_.trailers = request_trailers_;
    }

    activation_response_headers_ = log_context.responseHeaders().ptr();
    if (activation_response_headers_ != nullptr) {
      resp_header_num = activation_response_headers_->size();
      resp_header_bytes = activation_response_headers_->byteSize();
      encoding_state_.headers = const_cast<Http::ResponseHeaderMap*>(activation_response_headers_);
    }

    activation_response_trailers_ = log_context.responseTrailers().ptr();
    if (activation_response_trailers_ != nullptr) {
      resp_trailer_num = activation_response_trailers_->size();
      resp_trailer_bytes = activation_response_trailers_->byteSize();
      encoding_state_.trailers =
          const_cast<Http::ResponseTrailerMap*>(activation_response_trailers_);
    }

    req_->is_golang_processing_log = 1;
    dynamic_lib_->envoyGoFilterOnHttpLog(req_, int(log_context.accessLogType()), decoding_state,
                                         encoding_state, req_header_num, req_header_bytes,
                                         req_trailer_num, req_trailer_bytes, resp_header_num,
                                         resp_header_bytes, resp_trailer_num, resp_trailer_bytes);
    req_->is_golang_processing_log = 0;
    break;
  default:
    // skip calling with unsupported log types
    break;
  }
}

/*** common APIs for filter, both decode and encode ***/

GolangStatus Filter::doHeadersGo(ProcessorState& state, Http::RequestOrResponseHeaderMap& headers,
                                 bool end_stream) {
  ENVOY_LOG(debug, "golang filter passing header to golang, state: {}, end_stream: {}",
            state.stateStr(), end_stream);

  if (bypass_go_) {
    return GolangStatus::Continue;
  }

  initRequest();

  auto s = dynamic_cast<processState*>(&state);
  auto status = dynamic_lib_->envoyGoFilterOnHttpHeader(s, end_stream ? 1 : 0, headers.size(),
                                                        headers.byteSize());
  return static_cast<GolangStatus>(status);
}

bool Filter::doHeaders(ProcessorState& state, Http::RequestOrResponseHeaderMap& headers,
                       bool end_stream) {
  ENVOY_LOG(debug, "golang filter doHeaders, state: {}, end_stream: {}", state.stateStr(),
            end_stream);

  ASSERT(state.isBufferDataEmpty());

  state.headers = &headers;
  state.processHeader(end_stream);
  auto status = doHeadersGo(state, headers, end_stream);
  auto done = state.handleHeaderGolangStatus(status);
  if (done) {
    state.headers = nullptr;
  }
  return done;
}

bool Filter::doDataGo(ProcessorState& state, Buffer::Instance& data, bool end_stream) {
  ENVOY_LOG(debug, "golang filter passing data to golang, state: {}, end_stream: {}",
            state.stateStr(), end_stream);

  state.processData(end_stream);

  Buffer::Instance& buffer = state.doDataList.push(data);

  if (bypass_go_) {
    return state.handleDataGolangStatus(GolangStatus::Continue);
  }

  auto s = dynamic_cast<processState*>(&state);
  auto status = dynamic_lib_->envoyGoFilterOnHttpData(
      s, end_stream ? 1 : 0, reinterpret_cast<uint64_t>(&buffer), buffer.length());

  return state.handleDataGolangStatus(static_cast<GolangStatus>(status));
}

bool Filter::doData(ProcessorState& state, Buffer::Instance& data, bool end_stream) {
  ENVOY_LOG(debug, "golang filter doData, state: {}, end_stream: {}", state.stateStr(), end_stream);

  bool done = false;
  switch (state.filterState()) {
  case FilterState::WaitingData:
    done = doDataGo(state, data, end_stream);
    break;
  case FilterState::WaitingAllData:
    if (end_stream) {
      if (!state.isBufferDataEmpty()) {
        // NP: new data = data_buffer_ + data
        state.addBufferData(data);
        data.move(state.getBufferData());
      }
      // check state again since data_buffer may be full and sendLocalReply with 413.
      // TODO: better not trigger 413 here.
      if (state.filterState() == FilterState::WaitingAllData) {
        done = doDataGo(state, data, end_stream);
      }
      break;
    }
    // NP: not break, continue
    FALLTHRU;
  case FilterState::ProcessingHeader:
  case FilterState::ProcessingData:
    ENVOY_LOG(debug, "golang filter appending data to buffer");
    state.addBufferData(data);
    break;
  default:
    ENVOY_LOG(error, "unexpected state: {}", state.stateStr());
    // TODO: terminate stream?
    break;
  }

  ENVOY_LOG(debug, "golang filter doData, return: {}", done);

  return done;
}

bool Filter::doTrailerGo(ProcessorState& state, Http::HeaderMap& trailers) {
  ENVOY_LOG(debug, "golang filter passing trailers to golang, state: {}", state.stateStr());

  state.processTrailer();

  if (bypass_go_) {
    return state.handleTrailerGolangStatus(GolangStatus::Continue);
  }

  auto s = dynamic_cast<processState*>(&state);
  auto status = dynamic_lib_->envoyGoFilterOnHttpHeader(s, 1, trailers.size(), trailers.byteSize());

  return state.handleTrailerGolangStatus(static_cast<GolangStatus>(status));
}

bool Filter::doTrailer(ProcessorState& state, Http::HeaderMap& trailers) {
  ENVOY_LOG(debug, "golang filter doTrailer, state: {}", state.stateStr());

  ASSERT(!state.getEndStream() && !state.isProcessingEndStream());

  state.trailers = &trailers;

  bool done = false;
  Buffer::OwnedImpl body;
  switch (state.filterState()) {
  case FilterState::WaitingTrailer:
    done = doTrailerGo(state, trailers);
    break;
  case FilterState::WaitingData:
    done = doTrailerGo(state, trailers);
    break;
  case FilterState::WaitingAllData:
    ENVOY_LOG(debug, "golang filter data buffer is empty: {}", state.isBufferDataEmpty());
    // do data first
    if (!state.isBufferDataEmpty()) {
      done = doDataGo(state, state.getBufferData(), false);
      // NP: can not use done as condition here, since done will be false
      // maybe we can remove the done variable totally? by using state only?
      // continue trailers
      if (state.filterState() == FilterState::WaitingTrailer) {
        state.continueDoData();
        done = doTrailerGo(state, trailers);
      }
    } else {
      state.continueDoData();
      done = doTrailerGo(state, trailers);
    }
    break;
  case FilterState::ProcessingHeader:
  case FilterState::ProcessingData:
    // do nothing, wait previous task
    break;
  default:
    ENVOY_LOG(error, "unexpected state: {}", state.stateStr());
    // TODO: terminate stream?
    break;
  }

  ENVOY_LOG(debug, "golang filter doTrailer, return: {}, seen trailers: {}", done,
            state.trailers != nullptr);

  return done;
}

/*** APIs for go call C ***/

void Filter::continueStatusInternal(ProcessorState& state, GolangStatus status) {
  ASSERT(isThreadSafe());
  auto saved_state = state.filterState();

  auto done = state.handleGolangStatus(status);
  if (done) {
    switch (saved_state) {
    case FilterState::ProcessingHeader:
      // NP: should process data first filter seen the stream is end but go doesn't,
      // otherwise, the next filter will continue with end_stream = true.

      // NP: it is safe to continueDoData after continueProcessing
      // that means injectDecodedDataToFilterChain after continueDecoding while stream is not end
      if (state.isProcessingEndStream() || !state.isStreamEnd()) {
        state.continueProcessing();
      }
      break;

    case FilterState::ProcessingData:
      state.continueDoData();
      break;

    case FilterState::ProcessingTrailer:
      state.continueDoData();
      if (hasDestroyed()) {
        return;
      }
      state.continueProcessing();
      break;

    default:
      ASSERT(0, "unexpected state");
    }

    if (hasDestroyed()) {
      return;
    }
  }

  ENVOY_LOG(debug,
            "after done handle golang status, status: {}, state: {}, done: {}, seen trailers: {}",
            int(status), state.stateStr(), done, state.trailers != nullptr);

  // TODO: state should also grow in this case
  // state == WaitingData && bufferData is empty && seen trailers

  auto current_state = state.filterState();
  if ((current_state == FilterState::WaitingData &&
       (!state.isBufferDataEmpty() || state.getEndStream())) ||
      (current_state == FilterState::WaitingAllData && state.isStreamEnd())) {
    auto done = doDataGo(state, state.getBufferData(), state.getEndStream());
    if (done) {
      state.continueDoData();
      if (hasDestroyed()) {
        return;
      }
    } else {
      // do not process trailers when data is not finished
      return;
    }
  }

  if (state.filterState() == FilterState::WaitingTrailer && state.trailers != nullptr) {
    auto trailers = state.trailers;
    auto done = doTrailerGo(state, *trailers);
    if (done) {
      state.continueDoData();
      if (hasDestroyed()) {
        return;
      }
      state.continueProcessing();
    }
  }
}

void Filter::sendLocalReplyInternal(
    ProcessorState& state, Http::Code response_code, absl::string_view body_text,
    std::function<void(Http::ResponseHeaderMap& headers)> modify_headers,
    Grpc::Status::GrpcStatus grpc_status, absl::string_view details) {
  ASSERT(isThreadSafe());
  ENVOY_LOG(debug, "sendLocalReply Internal, state: {}, response code: {}", state.stateStr(),
            int(response_code));

  ENVOY_LOG(debug, "golang filter drain do data buffer before sendLocalReply");
  state.doDataList.clearAll();

  // drain buffer data if it's not empty, before sendLocalReply
  state.drainBufferData();

  state.sendLocalReply(response_code, body_text, modify_headers, grpc_status, details);
}

CAPIStatus
Filter::sendLocalReply(ProcessorState& state, Http::Code response_code, std::string body_text,
                       std::function<void(Http::ResponseHeaderMap& headers)> modify_headers,
                       Grpc::Status::GrpcStatus grpc_status, std::string details) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  ENVOY_LOG(debug, "sendLocalReply, response code: {}", int(response_code));

  // Always post to the dispatcher: inline execution from inside a Go cgo callback
  // would re-enter the C++ state machine before handle*GolangStatus consumes the
  // returned status, tripping its ASSERT (see #44704).
  auto weak_ptr = weak_from_this();
  postToWorker([this, &state, weak_ptr, response_code, body_text, modify_headers, grpc_status,
                details] {
    if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
      sendLocalReplyInternal(state, response_code, body_text, modify_headers, grpc_status, details);
    } else {
      ENVOY_LOG(debug, "golang filter has gone or destroyed in sendLocalReply");
    }
  });
  return CAPIStatus::CAPIOK;
};

CAPIStatus Filter::sendPanicReply(ProcessorState& state, absl::string_view details) {
  config_->stats().panic_error_.inc();
  if (config_->continueOnPanic()) {
    // A plugin that panics on every request no longer ends them, so this summary is sampled. The
    // Go shim still logs each panic with its stack trace.
    ENVOY_LOG_EVERY_POW_2(error, "[go_plugin_http][{}] {}", config_->pluginName(),
                          absl::StrCat("filter paniced, continuing with error details: ", details));
    return continueAfterPanic(state);
  }
  ENVOY_LOG(error, "[go_plugin_http][{}] {}", config_->pluginName(),
            absl::StrCat("filter paniced with error details: ", details));
  // We choose not to pass along the details in the response because
  // we don't want to leak the operational details of the service for security reasons.
  // Operators should be able to view the details via the log message above
  // and use the stats for o11y
  return sendLocalReply(state, Http::Code::InternalServerError, "error happened in filter\r\n",
                        nullptr, Grpc::Status::WellKnownGrpcStatus::Ok, "");
}

CAPIStatus Filter::continueStatus(ProcessorState& state, GolangStatus status) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  ENVOY_LOG(debug, "golang filter continue from Go, status: {}, state: {}", int(status),
            state.stateStr());

  // Always post to the dispatcher: inline execution from inside a Go cgo callback
  // would re-enter the C++ state machine before handle*GolangStatus consumes the
  // returned status, tripping its ASSERT (see #44704).
  auto weak_ptr = weak_from_this();
  postToWorker([this, &state, weak_ptr, status] {
    if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
      // A continued panic may already have finished the callback that this Continue was for.
      if (bypass_go_ && !state.isProcessingInGo()) {
        ENVOY_LOG(debug, "golang filter ignores a continue after a continued panic");
        return;
      }
      continueStatusInternal(state, status);
    } else {
      ENVOY_LOG(debug, "golang filter has gone or destroyed in continueStatus event");
    }
  });
  return CAPIStatus::CAPIOK;
}

// The shim reports a panic with Go still on the stack, as Running (recovered in the callback or
// a goroutine) or LocalReply (delayed to the next callback). Both leave the state in a Processing
// phase, so posting a Continue resumes the stream just like an async Continue from Go.
CAPIStatus Filter::continueAfterPanic(ProcessorState& state) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }

  // Set before the post, so that a callback the worker runs in the meantime, such as an early
  // response in the other direction, does not call Go either.
  bypass_go_ = true;

  auto weak_ptr = weak_from_this();
  postToWorker([this, &state, weak_ptr] {
    auto self = weak_ptr.lock();
    if (self == nullptr || hasDestroyed()) {
      ENVOY_LOG(debug, "golang filter has gone or destroyed in continueAfterPanic event");
      return;
    }
    // The plugin may have continued or sent a local reply itself before it panicked.
    if (!state.isProcessingInGo()) {
      return;
    }
    config_->stats().panic_continued_.inc();
    continueStatusInternal(state, GolangStatus::Continue);
    if (hasDestroyed()) {
      return;
    }
    // continueStatusInternal leaves trailers that arrived with no body waiting in WaitingData
    // (its TODO). Pass them on, so a panic does not stall the stream until it times out.
    if (state.filterState() == FilterState::WaitingData && state.isBufferDataEmpty() &&
        state.trailers != nullptr) {
      if (doTrailerGo(state, *state.trailers)) {
        state.continueProcessing();
      }
    }
  });
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::addData(ProcessorState& state, absl::string_view data, bool is_streaming) {
  if (state.filterState() == FilterState::ProcessingData) {
    // Calling add{Decoded,Encoded}Data when processing data will mess up the buffer management
    // in Golang filter. And more importantly, there is no need to use it to add data for now.
    ENVOY_LOG(error, "golang filter calls addData when processing data is not supported, use "
                     "`BufferInstance.Append` instead.");
    return CAPIStatus::CAPIInvalidPhase;
  }

  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }

  // On the worker thread we add data synchronously: state.addData() re-enters the filter chain
  // while the cgo call is still on the stack (same reentrancy model as continueStatus above).
  // Off the worker thread, we cannot touch the filter-chain buffer directly, so post a copy of
  // the data to the dispatcher; the lambda re-checks hasDestroyed() under acquire ordering since
  // onDestroy may have run between post and dispatch.
  if (isThreadSafe()) {
    Buffer::OwnedImpl buffer;
    buffer.add(data);
    state.addData(buffer, is_streaming);
    return CAPIStatus::CAPIOK;
  }

  auto weak_ptr = weak_from_this();
  auto data_str = std::string(data);
  postToWorker([this, weak_ptr, &state, data_str, is_streaming] {
    if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
      Buffer::OwnedImpl buffer;
      buffer.add(data_str);
      state.addData(buffer, is_streaming);
    } else {
      ENVOY_LOG(debug, "golang filter has gone or destroyed in addData");
    }
  });
  return CAPIStatus::CAPIYield;
}

CAPIStatus Filter::injectData(ProcessorState& state, absl::string_view data) {
  // Unlike addData, injectData is the *off-thread-only* path: it injects directly into the filter
  // chain via state.injectDataToFilterChain(), which must run on the worker thread but must not
  // run synchronously from within a cgo callback on that thread (it would re-enter the filter
  // chain while the data path is still mid-flight). Callers from inside a synchronous Go callback
  // are therefore rejected with CAPIInvalidScene below; the only legal caller is an off-thread
  // goroutine, whose work we forward to the worker via a dispatcher post.
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  if (state.filterState() != FilterState::ProcessingData) {
    ENVOY_LOG(error, "injectData is not supported when calling without processing data, use "
                     "`addData` instead.");
    return CAPIStatus::CAPIInvalidPhase;
  }

  if (isThreadSafe()) {
    ENVOY_LOG(error, "injectData is not supported when calling inside the callback context");
    return CAPIStatus::CAPIInvalidScene;
  }

  auto data_to_write = std::make_shared<Buffer::OwnedImpl>(data);
  auto weak_ptr = weak_from_this();
  postToWorker([this, &state, weak_ptr, data_to_write] {
    if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
      ENVOY_LOG(debug, "golang filter inject data to filter chain, length: {}",
                data_to_write->length());
      state.injectDataToFilterChain(*data_to_write, false);
    } else {
      ENVOY_LOG(debug, "golang filter has gone or destroyed in injectData event");
    }
  });

  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::getHeader(ProcessorState& state, absl::string_view key, uint64_t* value_data,
                             int* value_len) {
  // mutex_ is held across the inline read of the Envoy-owned header map below: it serialises
  // against onDestroy() so the worker thread cannot tear down the parent stream (and free the
  // header map) while this off-thread Go caller is mid-dereference. See has_destroyed_ comment
  // in the header for the full lifetime invariant.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto m = state.headers;
  if (m == nullptr) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  auto result = m->get(Http::LowerCaseString(key));

  if (!result.empty()) {
    auto str = result[0]->value().getStringView();
    *value_data = reinterpret_cast<uint64_t>(str.data());
    *value_len = str.length();
  }
  return CAPIStatus::CAPIOK;
}

void copyHeaderMapToGo(Http::HeaderMap& m, GoString* go_strs, char* go_buf) {
  auto i = 0;
  m.iterate([&i, &go_strs, &go_buf](const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    // It's safe to use StringView here, since we will copy them into Golang.
    auto key = header.key().getStringView();
    auto value = header.value().getStringView();

    auto len = key.length();
    // go_strs is the heap memory of go, and the length is twice the number of headers. So range it
    // is safe.
    go_strs[i].n = len;
    go_strs[i].p = go_buf;
    // go_buf is the heap memory of go, and the length is the total length of all keys and values in
    // the header. So use memcpy is safe.
    memcpy(go_buf, key.data(), len); // NOLINT(safe-memcpy)
    go_buf += len;
    i++;

    len = value.length();
    go_strs[i].n = len;
    // go_buf may be an invalid pointer in Golang side when len is 0.
    if (len > 0) {
      go_strs[i].p = go_buf;
      memcpy(go_buf, value.data(), len); // NOLINT(safe-memcpy)
      go_buf += len;
    }
    i++;
    return Http::HeaderMap::Iterate::Continue;
  });
}

CAPIStatus Filter::copyHeaders(ProcessorState& state, GoString* go_strs, char* go_buf) {
  // mutex_ is held across the inline iteration of the Envoy-owned header map below: it
  // serialises against onDestroy() so the worker thread cannot tear down the parent stream
  // (and free the header map) while this off-thread Go caller is mid-iteration. See
  // has_destroyed_ comment in the header for the full lifetime invariant.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto headers = state.headers;
  if (headers == nullptr) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  copyHeaderMapToGo(*headers, go_strs, go_buf);
  return CAPIStatus::CAPIOK;
}

// It won't take affect immediately while it's invoked from a Go thread, instead, it will post a
// callback to run in the envoy worker thread.
CAPIStatus Filter::setHeader(ProcessorState& state, absl::string_view key, absl::string_view value,
                             headerAction act) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto headers = state.headers;
  if (headers == nullptr) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }

  if (isThreadSafe()) {
    // it's safe to write header in the safe thread.
    switch (act) {
    case HeaderAdd:
      headers->addCopy(Http::LowerCaseString(key), value);
      break;

    case HeaderSet:
      headers->setCopy(Http::LowerCaseString(key), value);
      break;

    default:
      RELEASE_ASSERT(false, absl::StrCat("unknown header action: ", act));
    }
  } else {
    // should deep copy the string_view before post to dispatcher callback.
    auto key_str = std::string(key);
    auto value_str = std::string(value);

    auto weak_ptr = weak_from_this();
    // dispatch a callback to write header in the envoy safe thread, to make the write operation
    // safety. otherwise, there might be race between reading in the envoy worker thread and writing
    // in the Go thread.
    postToWorker([this, headers, weak_ptr, key_str, value_str, act] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        switch (act) {
        case HeaderAdd:
          headers->addCopy(Http::LowerCaseString(key_str), value_str);
          break;

        case HeaderSet:
          headers->setCopy(Http::LowerCaseString(key_str), value_str);
          break;

        default:
          RELEASE_ASSERT(false, absl::StrCat("unknown header action: ", act));
        }
      } else {
        ENVOY_LOG(debug, "golang filter has gone or destroyed in setHeader");
      }
    });
  }

  return CAPIStatus::CAPIOK;
}

// It won't take affect immediately while it's invoked from a Go thread, instead, it will post a
// callback to run in the envoy worker thread.
CAPIStatus Filter::removeHeader(ProcessorState& state, absl::string_view key) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto headers = state.headers;
  if (headers == nullptr) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  if (isThreadSafe()) {
    // it's safe to write header in the safe thread.
    headers->remove(Http::LowerCaseString(key));
  } else {
    // should deep copy the string_view before post to dispatcher callback.
    auto key_str = std::string(key);

    auto weak_ptr = weak_from_this();
    // dispatch a callback to write header in the envoy safe thread, to make the write operation
    // safety. otherwise, there might be race between reading in the envoy worker thread and writing
    // in the Go thread.
    postToWorker([this, weak_ptr, headers, key_str] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        headers->remove(Http::LowerCaseString(key_str));
      } else {
        ENVOY_LOG(debug, "golang filter has gone or destroyed in removeHeader");
      }
    });
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::copyBuffer(ProcessorState& state, Buffer::Instance* buffer, char* data) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  if (!state.doDataList.checkExisting(buffer)) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  for (const Buffer::RawSlice& slice : buffer->getRawSlices()) {
    // data is the heap memory of go, and the length is the total length of buffer. So use memcpy is
    // safe.
    memcpy(data, static_cast<const char*>(slice.mem_), slice.len_); // NOLINT(safe-memcpy)
    data += slice.len_;
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::drainBuffer(ProcessorState& state, Buffer::Instance* buffer, uint64_t length) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  if (!state.doDataList.checkExisting(buffer)) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }

  buffer->drain(length);
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::setBufferHelper(ProcessorState& state, Buffer::Instance* buffer,
                                   absl::string_view& value, bufferAction action) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  if (!state.doDataList.checkExisting(buffer)) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  if (action == bufferAction::Set) {
    buffer->drain(buffer->length());
    buffer->add(value);
  } else if (action == bufferAction::Prepend) {
    buffer->prepend(value);
  } else {
    buffer->add(value);
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::copyTrailers(ProcessorState& state, GoString* go_strs, char* go_buf) {
  // mutex_ is held across the inline iteration of the Envoy-owned trailer map below: it
  // serialises against onDestroy() so the worker thread cannot tear down the parent stream
  // (and free the trailer map) while this off-thread Go caller is mid-iteration. See
  // has_destroyed_ comment in the header for the full lifetime invariant.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto trailers = state.trailers;
  if (trailers == nullptr) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  copyHeaderMapToGo(*trailers, go_strs, go_buf);
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::setTrailer(ProcessorState& state, absl::string_view key, absl::string_view value,
                              headerAction act) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto trailers = state.trailers;
  if (trailers == nullptr) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  if (isThreadSafe()) {
    switch (act) {
    case HeaderAdd:
      trailers->addCopy(Http::LowerCaseString(key), value);
      break;

    case HeaderSet:
      trailers->setCopy(Http::LowerCaseString(key), value);
      break;

    default:
      RELEASE_ASSERT(false, absl::StrCat("unknown header action: ", act));
    }
  } else {
    // should deep copy the string_view before post to dispatcher callback.
    auto key_str = std::string(key);
    auto value_str = std::string(value);

    auto weak_ptr = weak_from_this();
    // dispatch a callback to write trailer in the envoy safe thread, to make the write operation
    // safety. otherwise, there might be race between reading in the envoy worker thread and
    // writing in the Go thread.
    postToWorker([this, trailers, weak_ptr, key_str, value_str, act] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        switch (act) {
        case HeaderAdd:
          trailers->addCopy(Http::LowerCaseString(key_str), value_str);
          break;

        case HeaderSet:
          trailers->setCopy(Http::LowerCaseString(key_str), value_str);
          break;

        default:
          RELEASE_ASSERT(false, absl::StrCat("unknown header action: ", act));
        }
      } else {
        ENVOY_LOG(debug, "golang filter has gone or destroyed in setTrailer");
      }
    });
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::removeTrailer(ProcessorState& state, absl::string_view key) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto trailers = state.trailers;
  if (trailers == nullptr) {
    ENVOY_LOG(debug, "invoking cgo api at invalid state: {}", __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }
  if (isThreadSafe()) {
    trailers->remove(Http::LowerCaseString(key));
  } else {
    // should deep copy the string_view before post to dispatcher callback.
    auto key_str = std::string(key);

    auto weak_ptr = weak_from_this();
    // dispatch a callback to write trailer in the envoy safe thread, to make the write operation
    // safety. otherwise, there might be race between reading in the envoy worker thread and writing
    // in the Go thread.
    postToWorker([this, trailers, weak_ptr, key_str] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        trailers->remove(Http::LowerCaseString(key_str));
      } else {
        ENVOY_LOG(debug, "golang filter has gone or destroyed in removeTrailer");
      }
    });
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::setUpstreamOverrideHost(ProcessorState& state, absl::string_view host,
                                           bool strict) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  if (!state.isProcessingInGo()) {
    ENVOY_LOG(debug, "golang filter is not processing Go");
    return CAPIStatus::CAPINotInGo;
  }
  auto* s = dynamic_cast<DecodingProcessorState*>(&state);
  if (s == nullptr) {
    ENVOY_LOG(debug,
              "golang filter invoking cgo api setUpstreamOverrideHost at invalid state: {}, "
              "which must be DecodingProcessorState",
              __func__);
    return CAPIStatus::CAPIInvalidPhase;
  }

  if (!Http::Utility::parseAuthority(host).is_ip_address_) {
    ENVOY_LOG(debug, "host is not a valid IP address");
    return CAPIStatus::CAPIInvalidIPAddress;
  }

  if (isThreadSafe()) {
    // it's safe to write header in the safe thread.
    s->setUpstreamOverrideHost(
        Upstream::LoadBalancerContext::OverrideHost{std::string(host), strict});
  } else {
    // should deep copy the string_view before post to dispatcher callback.
    auto host_str = std::string(host);

    auto weak_ptr = weak_from_this();
    // dispatch a callback to write header in the envoy safe thread, to make the write operation
    // safety. otherwise, there might be race between reading in the envoy worker thread and writing
    // in the Go thread.
    postToWorker([this, s, weak_ptr, host_str, strict] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        s->setUpstreamOverrideHost(
            Upstream::LoadBalancerContext::OverrideHost{std::string(host_str), strict});
      } else {
        ENVOY_LOG(debug, "golang filter has gone or destroyed in setUpstreamOverrideHost");
      }
    });
  }

  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::clearRouteCache(bool refresh) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  if (isThreadSafe()) {
    clearRouteCacheInternal(refresh);
  } else {
    ENVOY_LOG(debug, "golang filter posting clear route cache callback");
    auto weak_ptr = weak_from_this();
    postToWorker([this, weak_ptr, refresh] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        clearRouteCacheInternal(refresh);
      } else {
        ENVOY_LOG(info, "golang filter has gone or destroyed in clearRouteCache");
      }
    });
  }
  return CAPIStatus::CAPIOK;
}

void Filter::clearRouteCacheInternal(bool refresh) {
  ENVOY_LOG(debug, "golang filter clearing route cache, refresh: {}", refresh);
  decoding_state_.getFilterCallbacks()->downstreamCallbacks()->clearRouteCache();
  if (refresh) {
    // When the route cache is clear, the next call to route() will refresh the cache and return the
    // pointer to the latest matched route. We don't need the returned pointer.
    decoding_state_.getFilterCallbacks()->route();
  }
}

CAPIStatus Filter::getIntegerValue(int id, uint64_t* value) {
  // mutex_ is held across the inline reads of streamInfo() and its SSL/upstream sub-objects
  // below: it serialises against onDestroy() so the worker thread cannot tear down the parent
  // stream (and free StreamInfo) while this off-thread Go caller is mid-dereference. See
  // has_destroyed_ comment in the header for the full lifetime invariant.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  switch (static_cast<EnvoyValue>(id)) {
  case EnvoyValue::Protocol:
    if (!streamInfo().protocol().has_value()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = static_cast<uint64_t>(streamInfo().protocol().value());
    break;
  case EnvoyValue::ResponseCode:
    if (!streamInfo().responseCode().has_value()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = streamInfo().responseCode().value();
    break;
  case EnvoyValue::AttemptCount:
    if (!streamInfo().attemptCount().has_value()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = streamInfo().attemptCount().value();
    break;
  // SSL Integer/Boolean values
  case EnvoyValue::SslConnectionExists: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    *value = (ssl != nullptr) ? 1 : 0;
    break;
  }
  case EnvoyValue::SslPeerCertificatePresented: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = ssl->peerCertificatePresented() ? 1 : 0;
    break;
  }
  case EnvoyValue::SslPeerCertificateValidated: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = ssl->peerCertificateValidated() ? 1 : 0;
    break;
  }
  case EnvoyValue::SslCiphersuiteId: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    auto cipher_id = ssl->ciphersuiteId();
    if (cipher_id == SSL_INVALID_CIPHERSUITE_ID) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = cipher_id;
    break;
  }
  case EnvoyValue::SslValidFromPeerCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    auto time_val = ssl->validFromPeerCertificate();
    if (!time_val.has_value()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = std::chrono::duration_cast<std::chrono::seconds>(time_val.value().time_since_epoch())
                 .count();
    break;
  }
  case EnvoyValue::SslExpirationPeerCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    auto time_val = ssl->expirationPeerCertificate();
    if (!time_val.has_value()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    *value = std::chrono::duration_cast<std::chrono::seconds>(time_val.value().time_since_epoch())
                 .count();
    break;
  }
  default:
    RELEASE_ASSERT(false, absl::StrCat("invalid integer value id: ", id));
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::getStringValue(int id, uint64_t* value_data, int* value_len) {
  // mutex_ has two roles here:
  //   1) it serialises writes to req_->strValue across off-thread Go callers, and
  //   2) it is held across the inline streamInfo() / SSL / upstream-info dereferences below,
  //      stalling onDestroy() so the worker thread cannot tear down the parent stream (and
  //      free StreamInfo) while this off-thread Go caller is mid-read.
  // See has_destroyed_ comment in the header for the full lifetime invariant.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  // refer the string to req_->strValue, not deep clone, make sure it won't be freed while reading
  // it on the Go side.
  switch (static_cast<EnvoyValue>(id)) {
  case EnvoyValue::RouteName:
    req_->strValue = streamInfo().getRouteName();
    break;
  case EnvoyValue::FilterChainName: {
    const auto filter_chain_info = streamInfo().downstreamAddressProvider().filterChainInfo();
    req_->strValue =
        filter_chain_info.has_value() ? std::string(filter_chain_info->name()) : std::string();
    break;
  }
  case EnvoyValue::ResponseCodeDetails:
    if (!streamInfo().responseCodeDetails().has_value()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = streamInfo().responseCodeDetails().value();
    break;
  case EnvoyValue::DownstreamLocalAddress:
    req_->strValue = streamInfo().downstreamAddressProvider().localAddress()->asString();
    break;
  case EnvoyValue::DownstreamRemoteAddress:
    req_->strValue = streamInfo().downstreamAddressProvider().remoteAddress()->asString();
    break;
  case EnvoyValue::UpstreamLocalAddress:
    if (streamInfo().upstreamInfo() && streamInfo().upstreamInfo()->upstreamLocalAddress()) {
      req_->strValue = streamInfo().upstreamInfo()->upstreamLocalAddress()->asString();
    } else {
      return CAPIStatus::CAPIValueNotFound;
    }
    break;
  case EnvoyValue::UpstreamRemoteAddress:
    if (streamInfo().upstreamInfo() && streamInfo().upstreamInfo()->upstreamRemoteAddress()) {
      req_->strValue = streamInfo().upstreamInfo()->upstreamRemoteAddress()->asString();
    } else {
      return CAPIStatus::CAPIValueNotFound;
    }
    break;
  case EnvoyValue::UpstreamClusterName:
    if (const auto cluster_info = streamInfo().upstreamClusterInfo()) {
      req_->strValue = cluster_info->name();
    } else {
      return CAPIStatus::CAPIValueNotFound;
    }
    break;
  case EnvoyValue::VirtualClusterName:
    if (!streamInfo().virtualClusterName().has_value()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = streamInfo().virtualClusterName().value();
    break;
  // SSL String values
  case EnvoyValue::SslSha256PeerCertificateDigest: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->sha256PeerCertificateDigest();
    break;
  }
  case EnvoyValue::SslSerialNumberPeerCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->serialNumberPeerCertificate();
    break;
  }
  case EnvoyValue::SslSubjectPeerCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->subjectPeerCertificate();
    break;
  }
  case EnvoyValue::SslIssuerPeerCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->issuerPeerCertificate();
    break;
  }
  case EnvoyValue::SslSubjectLocalCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->subjectLocalCertificate();
    break;
  }
  case EnvoyValue::SslTlsVersion: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->tlsVersion();
    break;
  }
  case EnvoyValue::SslCiphersuiteString: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    auto cipher_val = ssl->ciphersuiteString();
    if (cipher_val.empty()) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = std::string(cipher_val);
    break;
  }
  case EnvoyValue::SslSessionId: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->sessionId();
    break;
  }
  case EnvoyValue::SslUrlEncodedPemEncodedPeerCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->urlEncodedPemEncodedPeerCertificate();
    break;
  }
  case EnvoyValue::SslUrlEncodedPemEncodedPeerCertificateChain: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    req_->strValue = ssl->urlEncodedPemEncodedPeerCertificateChain();
    break;
  }
  // SSL String array values (serialized as null-separated strings)
  case EnvoyValue::SslUriSanPeerCertificate:
  case EnvoyValue::SslUriSanLocalCertificate:
  case EnvoyValue::SslDnsSansPeerCertificate:
  case EnvoyValue::SslDnsSansLocalCertificate: {
    const auto& ssl = streamInfo().downstreamAddressProvider().sslConnection();
    if (ssl == nullptr) {
      return CAPIStatus::CAPIValueNotFound;
    }
    absl::Span<const std::string> strings;
    switch (static_cast<EnvoyValue>(id)) {
    case EnvoyValue::SslUriSanPeerCertificate:
      strings = ssl->uriSanPeerCertificate();
      break;
    case EnvoyValue::SslUriSanLocalCertificate:
      strings = ssl->uriSanLocalCertificate();
      break;
    case EnvoyValue::SslDnsSansPeerCertificate:
      strings = ssl->dnsSansPeerCertificate();
      break;
    case EnvoyValue::SslDnsSansLocalCertificate:
      strings = ssl->dnsSansLocalCertificate();
      break;
    default:
      PANIC("unreachable");
    }
    // Serialize to null-separated string
    req_->strValue.clear();
    for (size_t i = 0; i < strings.size(); ++i) {
      if (i > 0) {
        req_->strValue.push_back('\0');
      }
      req_->strValue.append(strings[i]);
    }
    break;
  }
  default:
    RELEASE_ASSERT(false, absl::StrCat("invalid string value id: ", id));
  }

  *value_data = reinterpret_cast<uint64_t>(req_->strValue.data());
  *value_len = req_->strValue.length();
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::getDynamicMetadata(const std::string& filter_name, uint64_t* buf_data,
                                      int* buf_len) {
  // mutex_ serializes writes to req_->strValue across off-thread Go callers.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  if (!isThreadSafe()) {
    auto weak_ptr = weak_from_this();
    ENVOY_LOG(debug, "golang filter getDynamicMetadata posting request to dispatcher");
    getDispatcher().post([this, weak_ptr, filter_name, buf_data, buf_len] {
      ENVOY_LOG(debug, "golang filter getDynamicMetadata request in worker thread");
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        populateSliceWithMetadata(filter_name, buf_data, buf_len);
        dynamic_lib_->envoyGoRequestSemaDec(req_);
      } else {
        ENVOY_LOG(info, "golang filter has gone or destroyed in getDynamicMetadata");
      }
    });
    return CAPIStatus::CAPIYield;
  } else {
    ENVOY_LOG(debug, "golang filter getDynamicMetadata replying directly");
    populateSliceWithMetadata(filter_name, buf_data, buf_len);
  }

  return CAPIStatus::CAPIOK;
}

void Filter::populateSliceWithMetadata(const std::string& filter_name, uint64_t* buf_data,
                                       int* buf_len) {
  const auto& metadata = streamInfo().dynamicMetadata().filter_metadata();
  const auto filter_it = metadata.find(filter_name);
  if (filter_it != metadata.end()) {
    std::ignore = filter_it->second.SerializeToString(&req_->strValue);
    *buf_data = reinterpret_cast<uint64_t>(req_->strValue.data());
    *buf_len = req_->strValue.length();
  }
}

CAPIStatus Filter::setDynamicMetadata(std::string filter_name, std::string key,
                                      absl::string_view buf) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  if (!isThreadSafe()) {
    auto weak_ptr = weak_from_this();
    // Since go only waits for the CAPI return code we need to create a deep copy
    // of the buffer slice and pass that to the dispatcher.
    auto buff_copy = std::string(buf);
    postToWorker([this, weak_ptr, filter_name, key, buff_copy] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        ASSERT(isThreadSafe());
        setDynamicMetadataInternal(filter_name, key, buff_copy);
      } else {
        ENVOY_LOG(info, "golang filter has gone or destroyed in setDynamicMetadata");
      }
    });
    return CAPIStatus::CAPIOK;
  }

  // it's safe to do it here since we are in the safe envoy worker thread now.
  setDynamicMetadataInternal(filter_name, key, buf);
  return CAPIStatus::CAPIOK;
}

void Filter::setDynamicMetadataInternal(std::string filter_name, std::string key,
                                        const absl::string_view& buf) {
  Protobuf::Struct value;
  Protobuf::Value v;
  std::ignore = v.ParseFromArray(buf.data(), buf.length());

  (*value.mutable_fields())[key] = v;

  streamInfo().setDynamicMetadata(filter_name, value);
}

CAPIStatus Filter::setStringFilterState(absl::string_view key, absl::string_view value,
                                        int /*state_type*/, int life_span, int stream_sharing) {
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  if (isThreadSafe()) {
    streamInfo().filterState()->setData(
        key, std::make_shared<Router::StringAccessorImpl>(value),
        static_cast<StreamInfo::FilterState::LifeSpan>(life_span),
        static_cast<StreamInfo::StreamSharingMayImpactPooling>(stream_sharing));
  } else {
    auto key_str = std::string(key);
    auto filter_state = std::make_shared<Router::StringAccessorImpl>(value);
    auto weak_ptr = weak_from_this();
    postToWorker([this, weak_ptr, key_str, filter_state, life_span, stream_sharing] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        streamInfo().filterState()->setData(
            key_str, filter_state, static_cast<StreamInfo::FilterState::LifeSpan>(life_span),
            static_cast<StreamInfo::StreamSharingMayImpactPooling>(stream_sharing));
      } else {
        ENVOY_LOG(info, "golang filter has gone or destroyed in setStringFilterState");
      }
    });
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::getStringFilterState(absl::string_view key, uint64_t* value_data,
                                        int* value_len) {
  // mutex_ serializes writes to req_->strValue across off-thread Go callers.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  if (isThreadSafe()) {
    auto go_filter_state = streamInfo().filterState()->getDataReadOnly<Router::StringAccessor>(key);
    if (go_filter_state) {
      req_->strValue = go_filter_state->asString();
      *value_data = reinterpret_cast<uint64_t>(req_->strValue.data());
      *value_len = req_->strValue.length();
    }
  } else {
    auto key_str = std::string(key);
    auto weak_ptr = weak_from_this();
    getDispatcher().post([this, weak_ptr, key_str, value_data, value_len] {
      if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
        auto go_filter_state =
            streamInfo().filterState()->getDataReadOnly<Router::StringAccessor>(key_str);
        if (go_filter_state) {
          req_->strValue = go_filter_state->asString();
          *value_data = reinterpret_cast<uint64_t>(req_->strValue.data());
          *value_len = req_->strValue.length();
        }
        dynamic_lib_->envoyGoRequestSemaDec(req_);
      } else {
        ENVOY_LOG(info, "golang filter has gone or destroyed in getStringFilterState");
      }
    });
    return CAPIStatus::CAPIYield;
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus Filter::getStringProperty(absl::string_view path, uint64_t* value_data, int* value_len,
                                     int* rc) {
  // mutex_ serializes writes to req_->strValue across off-thread Go callers.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  // to access the headers_ and its friends we need to hold the lock
  activation_request_headers_ = request_headers_;

  if (isThreadSafe()) {
    return getStringPropertyCommon(path, value_data, value_len);
  }

  auto weak_ptr = weak_from_this();
  getDispatcher().post([this, weak_ptr, path, value_data, value_len, rc] {
    if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
      *rc = getStringPropertyCommon(path, value_data, value_len);
      dynamic_lib_->envoyGoRequestSemaDec(req_);
    } else {
      ENVOY_LOG(info, "golang filter has gone or destroyed in getStringProperty");
    }
  });
  return CAPIStatus::CAPIYield;
}

CAPIStatus Filter::getStringPropertyCommon(absl::string_view path, uint64_t* value_data,
                                           int* value_len) {
  activation_info_ = &streamInfo();
  CAPIStatus status = getStringPropertyInternal(path, &req_->strValue);
  if (status == CAPIStatus::CAPIOK) {
    *value_data = reinterpret_cast<uint64_t>(req_->strValue.data());
    *value_len = req_->strValue.length();
  }
  return status;
}

std::optional<google::api::expr::runtime::CelValue> Filter::findValue(absl::string_view name,
                                                                      Protobuf::Arena* arena) {
  // as we already support getting/setting FilterState, we don't need to implement
  // getProperty with non-attribute name & setProperty which actually work on FilterState
  return StreamActivation::FindValue(name, arena);
  // we don't need to call resetActivation as activation_xx_ is overridden when we get property
}

CAPIStatus Filter::getStringPropertyInternal(absl::string_view path, std::string* result) {
  using google::api::expr::runtime::CelValue;

  bool first = true;
  CelValue value;
  Protobuf::Arena arena;

  size_t start = 0;
  while (true) {
    if (start >= path.size()) {
      break;
    }

    size_t end = path.find('.', start);
    if (end == absl::string_view::npos) {
      end = start + path.size();
    }
    auto part = path.substr(start, end - start);
    start = end + 1;

    if (first) {
      // top-level identifier
      first = false;
      auto top_value = findValue(toAbslStringView(part), &arena);
      if (!top_value.has_value()) {
        return CAPIStatus::CAPIValueNotFound;
      }
      value = top_value.value();
    } else if (value.IsMap()) {
      auto& map = *value.MapOrDie();
      auto field = map[CelValue::CreateStringView(toAbslStringView(part))];
      if (!field.has_value()) {
        return CAPIStatus::CAPIValueNotFound;
      }
      value = field.value();
    } else if (value.IsMessage()) {
      auto msg = value.MessageOrDie();
      if (msg == nullptr) {
        return CAPIStatus::CAPIValueNotFound;
      }
      const Protobuf::Descriptor* desc = msg->GetDescriptor();
      const Protobuf::FieldDescriptor* field_desc = desc->FindFieldByName(std::string(part));
      if (field_desc == nullptr) {
        return CAPIStatus::CAPIValueNotFound;
      }
      if (field_desc->is_map()) {
        value = CelValue::CreateMap(
            Protobuf::Arena::Create<google::api::expr::runtime::FieldBackedMapImpl>(
                &arena, msg, field_desc, &arena));
      } else if (field_desc->is_repeated()) {
        value = CelValue::CreateList(
            Protobuf::Arena::Create<google::api::expr::runtime::FieldBackedListImpl>(
                &arena, msg, field_desc, &arena));
      } else {
        auto status =
            google::api::expr::runtime::CreateValueFromSingleField(msg, field_desc, &arena, &value);
        if (!status.ok()) {
          return CAPIStatus::CAPIInternalFailure;
        }
      }
    } else if (value.IsList()) {
      auto& list = *value.ListOrDie();
      int idx = 0;
      if (!absl::SimpleAtoi(toAbslStringView(part), &idx)) {
        return CAPIStatus::CAPIValueNotFound;
      }
      if (idx < 0 || idx >= list.size()) {
        return CAPIStatus::CAPIValueNotFound;
      }
      value = list[idx];
    } else {
      return CAPIStatus::CAPIValueNotFound;
    }
  }

  return serializeStringValue(value, result);
}

CAPIStatus Filter::serializeStringValue(Filters::Common::Expr::CelValue value,
                                        std::string* result) {
  using Filters::Common::Expr::CelValue;
  const Protobuf::Message* out_message;

  switch (value.type()) {
  case CelValue::Type::kString:
    result->assign(value.StringOrDie().value().data(), value.StringOrDie().value().size());
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kBytes:
    result->assign(value.BytesOrDie().value().data(), value.BytesOrDie().value().size());
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kInt64:
    result->assign(absl::StrCat(value.Int64OrDie()));
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kUint64:
    result->assign(absl::StrCat(value.Uint64OrDie()));
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kDouble:
    result->assign(absl::StrCat(value.DoubleOrDie()));
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kBool:
    result->assign(value.BoolOrDie() ? "true" : "false");
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kDuration:
    result->assign(absl::FormatDuration(value.DurationOrDie()));
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kTimestamp:
    result->assign(absl::FormatTime(value.TimestampOrDie(), absl::UTCTimeZone()));
    return CAPIStatus::CAPIOK;
  case CelValue::Type::kMessage:
    out_message = value.MessageOrDie();
    result->clear();
    if (!out_message || out_message->SerializeToString(result)) {
      return CAPIStatus::CAPIOK;
    }
    return CAPIStatus::CAPISerializationFailure;
  case CelValue::Type::kMap: {
    // so far, only headers/trailers/filter state are in Map format, and we already have API to
    // fetch them
    ENVOY_LOG(error, "map type property result is not supported yet");
    return CAPIStatus::CAPISerializationFailure;
  }
  case CelValue::Type::kList: {
    ENVOY_LOG(error, "list type property result is not supported yet");
    return CAPIStatus::CAPISerializationFailure;
  }
  default:
    return CAPIStatus::CAPISerializationFailure;
  }
}

bool Filter::initRequest() {
  if (req_->configId == 0) {
    req_->setWeakFilter(weak_from_this());
    req_->configId = getMergedConfigId();
    return true;
  }
  return false;
}

void Filter::deferredDeleteRequest(HttpRequestInternal* req) {
  ASSERT(req == req_, "invalid request pointer");
  auto& dispatcher = getDispatcher();
  if (dispatcher.isThreadSafe()) {
    auto r = std::make_unique<HttpRequestInternalWrapper>(req);
    dispatcher.deferredDelete(std::move(r));
  } else {
    dispatcher.post([&dispatcher, req] {
      auto r = std::make_unique<HttpRequestInternalWrapper>(req);
      dispatcher.deferredDelete(std::move(r));
    });
  }
}

CAPIStatus Filter::getSecret(const absl::string_view name, uint64_t* value_data, int* value_len) {
  // mutex_ serializes writes to req_->strValue across off-thread Go callers.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }

  auto populateFilter = [](Filter& f, const absl::string_view name, uint64_t* value_data,
                           int* value_len) {
    auto maybe_secret = f.config_->getSecretReader().secret(std::string(name));
    if (!maybe_secret.has_value()) {
      *value_len = -1;
    } else {
      f.req_->strValue = maybe_secret.value();
      *value_data = reinterpret_cast<uint64_t>(f.req_->strValue.data());
      *value_len = f.req_->strValue.length();
    }
  };
  ENVOY_LOG(debug, "golang filter getSecret '{}'", name);
  if (isThreadSafe()) {
    ENVOY_LOG(debug, "golang filter getSecret replying directly");
    populateFilter(*this, name, value_data, value_len);
    return CAPIStatus::CAPIOK;
  } else {
    ENVOY_LOG(debug, "golang filter getSecret posting request to dispatcher");
    auto weak_ptr = weak_from_this();
    getDispatcher().post(
        [this, populateFilter, weak_ptr, name = std::string(name), value_data, value_len] {
          ENVOY_LOG(debug, "golang filter getSecret request in worker thread");
          if (auto self = weak_ptr.lock(); self != nullptr && !hasDestroyed()) {
            populateFilter(*this, name, value_data, value_len);
            dynamic_lib_->envoyGoRequestSemaDec(req_);
          } else {
            ENVOY_LOG(info, "golang filter has gone or destroyed in getSecret");
          }
        });
    return CAPIStatus::CAPIYield;
  }
}

CAPIStatus Filter::setDrainConnectionUponCompletion() {
  // mutex_ is held across the inline streamInfo() dereference below: it serialises against
  // onDestroy() so the worker thread cannot tear down the parent stream (and free StreamInfo)
  // while this off-thread Go caller is mid-write. See has_destroyed_ comment in the header for
  // the full lifetime invariant.
  Thread::OptionalLockGuard lock(offThreadMutex());
  if (hasDestroyed()) {
    ENVOY_LOG(debug, "golang filter has been destroyed");
    return CAPIStatus::CAPIFilterIsDestroy;
  }
  streamInfo().setShouldDrainConnectionUponCompletion(true);
  return CAPIStatus::CAPIOK;
}

/* ConfigId */

uint64_t Filter::getMergedConfigId() {
  Http::StreamFilterCallbacks* callbacks = decoding_state_.getFilterCallbacks();

  auto id = config_->getConfigId();

  // get all of the per route config
  auto route_config_list = Http::Utility::getAllPerFilterConfig<FilterConfigPerRoute>(callbacks);
  ENVOY_LOG(debug, "golang filter route config list length: {}.", route_config_list.size());
  for (const FilterConfigPerRoute& typed_config : route_config_list) {
    id = typed_config.getPluginConfigId(id, config_->pluginName());
  }

  return id;
}

/*** FilterConfig ***/

FilterConfig::FilterConfig(
    const envoy::extensions::filters::http::golang::v3alpha::Config& proto_config,
    Dso::HttpFilterDsoPtr dso_lib, const std::string& stats_prefix,
    Server::Configuration::GenericFactoryContext& context)
    : plugin_name_(proto_config.plugin_name()), so_id_(proto_config.library_id()),
      so_path_(proto_config.library_path()), plugin_config_(proto_config.plugin_config()),
      concurrency_(context.serverFactoryContext().options().concurrency()),
      continue_on_panic_(proto_config.panic_policy() ==
                         envoy::extensions::filters::http::golang::v3alpha::Config::CONTINUE),
      memory_limit_bytes_(PROTOBUF_GET_OPTIONAL_WRAPPED(proto_config, library_memory_limit_bytes)),
      stats_(GolangFilterStats::generateStats(stats_prefix, context.scope())), dso_lib_(dso_lib),
      // The metrics that the Go plugin defines itself are named by the plugin alone and are not
      // related to the stat prefix of this filter, so they live in a scope of their own that is
      // created from the server's scope rather than from the scope of this context.
      metric_store_(
          std::make_shared<MetricStore>(context.serverFactoryContext().scope().createScope(""))),
      secret_reader_(std::make_shared<SecretReader>(proto_config, context)) {};

namespace {

constexpr GoInt64 NoMemoryLimit = std::numeric_limits<GoInt64>::max();

std::string describeMemoryLimit(GoInt64 limit) {
  return limit == NoMemoryLimit ? std::string("none") : std::format("{} bytes", limit);
}

} // namespace

MemoryLimitRegistry& MemoryLimitRegistry::get() {
  MUTABLE_CONSTRUCT_ON_FIRST_USE(MemoryLimitRegistry);
}

MemoryLimitRegistry::HandlePtr MemoryLimitRegistry::add(const std::string& library_id,
                                                        Dso::HttpFilterDsoPtr dso, uint64_t limit) {
  // The proto validation keeps the value within int64.
  const GoInt64 go_limit = limit == 0 ? NoMemoryLimit : static_cast<GoInt64>(limit);
  const void* runtime = dso->handle();
  absl::MutexLock lock(mutex_);
  const uint64_t id = next_id_++;
  auto [it, inserted] = libraries_.try_emplace(runtime);
  Library& library = it->second;
  if (inserted) {
    library.dso = std::move(dso);
  }
  library.limits.emplace_back(id, go_limit);
  const GoInt64 previous = setLimit(library_id, library, go_limit);
  if (inserted) {
    library.original = previous;
  }
  return std::make_unique<Handle>(*this, runtime, library_id, id);
}

void MemoryLimitRegistry::remove(const void* runtime, const std::string& library_id, uint64_t id) {
  absl::MutexLock lock(mutex_);
  auto it = libraries_.find(runtime);
  ASSERT(it != libraries_.end());
  Library& library = it->second;
  const bool newest = library.limits.back().first == id;
  library.limits.remove_if([id](const auto& entry) { return entry.first == id; });
  if (!newest) {
    return;
  }
  if (!library.limits.empty()) {
    setLimit(library_id, library, library.limits.back().second);
    return;
  }
  setLimit(library_id, library, library.original);
  libraries_.erase(it);
}

GoInt64 MemoryLimitRegistry::setLimit(const std::string& library_id, Library& library,
                                      GoInt64 limit) {
  const GoInt64 previous = library.dso->envoyGoFilterSetMemoryLimit(limit);
  if (previous != limit) {
    ENVOY_LOG(info, "golang filter: memory limit of library {} changed from {} to {}", library_id,
              describeMemoryLimit(previous), describeMemoryLimit(limit));
  }
  return previous;
}

void FilterConfig::applyMemoryLimit() {
  if (!memory_limit_bytes_.has_value()) {
    return;
  }
  if (!dso_lib_->memoryLimitSupported()) {
    stats_.memory_limit_unsupported_.inc();
    ENVOY_LOG(warn,
              "golang filter: library {} was built with a Go SDK that does not support "
              "library_memory_limit_bytes, loading it without a memory limit",
              so_id_);
    return;
  }
  memory_limit_ = MemoryLimitRegistry::get().add(so_id_, dso_lib_, *memory_limit_bytes_);
}

absl::Status FilterConfig::newGoPluginConfig() {
  ENVOY_LOG(debug, "initializing golang filter config");
  std::string buf;
  auto res = plugin_config_.SerializeToString(&buf);
  ASSERT(res, "SerializeToString should always successful");
  auto buf_ptr = reinterpret_cast<unsigned long long>(buf.data());
  auto name_ptr = reinterpret_cast<unsigned long long>(plugin_name_.data());

  config_ = new httpConfigInternal(weak_from_this());
  config_->plugin_name_ptr = name_ptr;
  config_->plugin_name_len = plugin_name_.length();
  config_->config_ptr = buf_ptr;
  config_->config_len = buf.length();
  config_->is_route_config = 0;
  config_->concurrency = concurrency_;

  config_id_ = dso_lib_->envoyGoFilterNewHttpPluginConfig(config_);

  if (config_id_ == 0) {
    return absl::InvalidArgumentError(
        std::format("golang filter failed to parse plugin config: {} {}", so_id_, so_path_));
  }

  ENVOY_LOG(debug, "golang filter new plugin config, id: {}", config_id_);
  // Set the limit only once the plugin has accepted its config.
  applyMemoryLimit();
  return absl::OkStatus();
}

FilterConfig::~FilterConfig() {
  if (config_id_ > 0) {
    dso_lib_->envoyGoFilterDestroyHttpPluginConfig(config_id_, 0);
  }
}

CAPIStatus FilterConfig::defineMetric(uint32_t metric_type, absl::string_view name,
                                      uint32_t* metric_id) {
  Thread::LockGuard lock(mutex_);
  if (metric_type > static_cast<uint32_t>(MetricType::Max)) {
    return CAPIStatus::CAPIValueNotFound;
  }

  auto type = static_cast<MetricType>(metric_type);

  Stats::StatNameManagedStorage storage(name, metric_store_->scope_->symbolTable());
  Stats::StatName stat_name = storage.statName();
  if (type == MetricType::Counter) {
    auto id = metric_store_->nextCounterMetricId();
    auto c = &metric_store_->scope_->counterFromStatName(stat_name);
    metric_store_->counters_.emplace(id, c);
    *metric_id = id;
  } else if (type == MetricType::Gauge) {
    auto id = metric_store_->nextGaugeMetricId();
    auto g =
        &metric_store_->scope_->gaugeFromStatName(stat_name, Stats::Gauge::ImportMode::Accumulate);
    metric_store_->gauges_.emplace(id, g);
    *metric_id = id;
  } else { // (type == MetricType::Histogram)
    ASSERT(type == MetricType::Histogram);
    auto id = metric_store_->nextHistogramMetricId();
    auto h = &metric_store_->scope_->histogramFromStatName(stat_name,
                                                           Stats::Histogram::Unit::Unspecified);
    metric_store_->histograms_.emplace(id, h);
    *metric_id = id;
  }

  return CAPIStatus::CAPIOK;
}

CAPIStatus FilterConfig::incrementMetric(uint32_t metric_id, int64_t offset) {
  Thread::LockGuard lock(mutex_);
  auto type = static_cast<MetricType>(metric_id & MetricStore::kMetricTypeMask);
  if (type == MetricType::Counter) {
    auto it = metric_store_->counters_.find(metric_id);
    if (it != metric_store_->counters_.end()) {
      if (offset > 0) {
        it->second->add(offset);
      }
    }
  } else if (type == MetricType::Gauge) {
    auto it = metric_store_->gauges_.find(metric_id);
    if (it != metric_store_->gauges_.end()) {
      if (offset > 0) {
        it->second->add(offset);
      } else {
        it->second->sub(-offset);
      }
    }
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus FilterConfig::getMetric(uint32_t metric_id, uint64_t* value) {
  Thread::LockGuard lock(mutex_);
  auto type = static_cast<MetricType>(metric_id & MetricStore::kMetricTypeMask);
  if (type == MetricType::Counter) {
    auto it = metric_store_->counters_.find(metric_id);
    if (it != metric_store_->counters_.end()) {
      *value = it->second->value();
    }
  } else if (type == MetricType::Gauge) {
    auto it = metric_store_->gauges_.find(metric_id);
    if (it != metric_store_->gauges_.end()) {
      *value = it->second->value();
    }
  }
  return CAPIStatus::CAPIOK;
}

CAPIStatus FilterConfig::recordMetric(uint32_t metric_id, uint64_t value) {
  Thread::LockGuard lock(mutex_);
  auto type = static_cast<MetricType>(metric_id & MetricStore::kMetricTypeMask);
  if (type == MetricType::Counter) {
    auto it = metric_store_->counters_.find(metric_id);
    if (it != metric_store_->counters_.end()) {
      it->second->add(value);
    }
  } else if (type == MetricType::Gauge) {
    auto it = metric_store_->gauges_.find(metric_id);
    if (it != metric_store_->gauges_.end()) {
      it->second->set(value);
    }
  } else {
    ASSERT(type == MetricType::Histogram);
    auto it = metric_store_->histograms_.find(metric_id);
    if (it != metric_store_->histograms_.end()) {
      it->second->recordValue(value);
    }
  }
  return CAPIStatus::CAPIOK;
}

uint64_t FilterConfig::getConfigId() { return config_id_; }

FilterConfigPerRoute::FilterConfigPerRoute(
    const envoy::extensions::filters::http::golang::v3alpha::ConfigsPerRoute& config,
    Server::Configuration::ServerFactoryContext&) {
  // NP: dso may not loaded yet, can not invoke envoyGoFilterNewHttpPluginConfig yet.
  ENVOY_LOG(debug, "initializing per route golang filter config");

  for (const auto& it : config.plugins_config()) {
    auto plugin_name = it.first;
    auto route_plugin = it.second;
    RoutePluginConfigPtr conf = std::make_shared<RoutePluginConfig>(plugin_name, route_plugin);
    ENVOY_LOG(debug, "per route golang filter config, type_url: {}",
              route_plugin.config().type_url());
    plugins_config_.insert({plugin_name, std::move(conf)});
  }
}

uint64_t FilterConfigPerRoute::getPluginConfigId(uint64_t parent_id,
                                                 const std::string& plugin_name) const {
  auto it = plugins_config_.find(plugin_name);
  if (it != plugins_config_.end()) {
    return it->second->getMergedConfigId(parent_id);
  }
  ENVOY_LOG(debug, "golang filter not found plugin config: {}", plugin_name);
  // not found
  return parent_id;
}

RoutePluginConfig::RoutePluginConfig(
    const std::string plugin_name,
    const envoy::extensions::filters::http::golang::v3alpha::RouterPlugin& config)
    : plugin_name_(plugin_name), plugin_config_(config.config()) {

  ENVOY_LOG(debug, "initializing golang filter route plugin config, plugin_name: {}, type_url: {}",
            plugin_name_, config.config().type_url());

  dso_lib_ = Dso::DsoManager<Dso::HttpFilterDsoImpl>::getDsoByPluginName(plugin_name_);
  if (dso_lib_ == nullptr) {
    // RoutePluginConfig may be created before FilterConfig, so dso_lib_ may be null.
    // i.e. per route config is used in LDS route_config.
    return;
  }

  config_id_ = getConfigId();
  if (config_id_ == 0) {
    throw EnvoyException(
        std::format("golang filter failed to parse plugin config: {}", plugin_name_));
  }
  ENVOY_LOG(debug, "golang filter new per route '{}' plugin config, id: {}", plugin_name_,
            config_id_);
};

RoutePluginConfig::~RoutePluginConfig() {
  absl::WriterMutexLock lock(mutex_);
  if (config_id_ > 0) {
    dso_lib_->envoyGoFilterDestroyHttpPluginConfig(config_id_, 0);
  }
  if (merged_config_id_ > 0 && config_id_ != merged_config_id_) {
    dso_lib_->envoyGoFilterDestroyHttpPluginConfig(merged_config_id_, 0);
  }
}

uint64_t RoutePluginConfig::getConfigId() {
  if (dso_lib_ == nullptr) {
    dso_lib_ = Dso::DsoManager<Dso::HttpFilterDsoImpl>::getDsoByPluginName(plugin_name_);
    ASSERT(dso_lib_ != nullptr, "load at the request time, so it should not be null");
  }

  std::string buf;
  auto res = plugin_config_.SerializeToString(&buf);
  ASSERT(res, "SerializeToString is always successful");
  auto buf_ptr = reinterpret_cast<unsigned long long>(buf.data());
  auto name_ptr = reinterpret_cast<unsigned long long>(plugin_name_.data());

  config_.plugin_name_ptr = name_ptr;
  config_.plugin_name_len = plugin_name_.length();
  config_.config_ptr = buf_ptr;
  config_.config_len = buf.length();
  config_.is_route_config = 1;
  return dso_lib_->envoyGoFilterNewHttpPluginConfig(&config_);
};

uint64_t RoutePluginConfig::getMergedConfigId(uint64_t parent_id) {
  {
    // this is the fast path for most cases.
    absl::ReaderMutexLock lock(mutex_);
    if (merged_config_id_ > 0 && cached_parent_id_ == parent_id) {
      return merged_config_id_;
    }
  }
  absl::WriterMutexLock lock(mutex_);
  if (merged_config_id_ > 0) {
    if (cached_parent_id_ == parent_id) {
      return merged_config_id_;
    }
    // upper level config changed, merged_config_id_ is outdated.
    // there is a concurrency race:
    // 1. when A envoy worker thread is using the cached merged_config_id_ and it will call into Go
    //    after some time.
    // 2. while B envoy worker thread may update the merged_config_id_ in getMergedConfigId, that
    //    will delete the id.
    // so, we delay deleting the id in the Go side.
    dso_lib_->envoyGoFilterDestroyHttpPluginConfig(merged_config_id_, 1);
  }

  if (config_id_ == 0) {
    config_id_ = getConfigId();
    RELEASE_ASSERT(config_id_, "TODO: terminate request or passthrough");
  }

  auto name_ptr = reinterpret_cast<unsigned long long>(plugin_name_.data());
  merged_config_id_ = dso_lib_->envoyGoFilterMergeHttpPluginConfig(name_ptr, plugin_name_.length(),
                                                                   parent_id, config_id_);
  ASSERT(merged_config_id_, "config id is always grows");
  ENVOY_LOG(debug, "golang filter merge '{}' plugin config, from {} + {} to {}", plugin_name_,
            parent_id, config_id_, merged_config_id_);

  cached_parent_id_ = parent_id;
  return merged_config_id_;
};

/* Secret manager */

namespace {
Secret::GenericSecretConfigProviderSharedPtr
secretsProvider(const envoy::extensions::transport_sockets::tls::v3::SdsSecretConfig& config,
                Server::Configuration::ServerFactoryContext& server_context,
                Init::Manager& init_manager) {
  if (config.has_sds_config()) {
    return server_context.secretManager().findOrCreateGenericSecretProvider(
        config.sds_config(), config.name(), server_context, init_manager, true);
  } else {
    return server_context.secretManager().findStaticGenericSecretProvider(config.name());
  }
}
} // namespace

SecretReader::SecretReader(
    const envoy::extensions::filters::http::golang::v3alpha::Config& proto_config,
    Server::Configuration::GenericFactoryContext& context) {
  if (proto_config.generic_secrets_size() > 0) {
    auto& server_context = context.serverFactoryContext();
    auto& init_manager = context.initManager();
    auto& tls = server_context.threadLocal();
    auto& api = server_context.api();
    auto& main_dispatcher = server_context.mainThreadDispatcher();
    for (auto& secret : proto_config.generic_secrets()) {
      // Check here to avoid creating unecessary sds provider
      if (secrets_.contains(secret.name())) {
        throw EnvoyException(absl::StrCat("duplicate secret ", secret.name()));
      }
      auto secret_provider = secretsProvider(secret, server_context, init_manager);
      if (secret_provider == nullptr) {
        throw EnvoyException(absl::StrCat("no secret provider found for ", secret.name()));
      }
      auto tlsp = THROW_OR_RETURN_VALUE(Secret::ThreadLocalGenericSecretProvider::create(
                                            std::move(secret_provider), tls, api, main_dispatcher),
                                        Secret::ThreadLocalGenericSecretProviderPtr);
      secrets_.emplace(secret.name(), std::move(tlsp));
    }
  }
}

std::optional<const std::string> SecretReader::secret(const std::string& name) const {
  auto secret = secrets_.find(name);
  if (secret != secrets_.end()) {
    return secret->second->secret();
  }
  return std::nullopt;
}

} // namespace Golang
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
