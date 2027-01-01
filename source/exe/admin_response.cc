#include "source/exe/admin_response.h"

#include <vector>

#include "envoy/server/admin.h"

#include "source/server/admin/admin_filter.h"
#include "source/server/admin/utils.h"

namespace Envoy {

const char AdminResponse::BeforeMoveRequestSync[] = "before-move-request";
const char AdminResponse::PtrSet::BeforeWaitForRequestDestructionSync[] =
    "before-wait-for-request-destruction";

AdminResponse::AdminResponse(Server::Instance& server, absl::string_view path,
                             absl::string_view method, SharedPtrSet response_set)
    : server_(server), opt_admin_(server.admin()), shared_response_set_(response_set) {
  request_headers_->setMethod(method);
  request_headers_->setPath(path);
}

AdminResponse::~AdminResponse() {
  cancel();
  // Register destruction while detaching before moving request_, so terminateAdminRequests() cannot
  // observe both a null request_ and no active request destruction while stats are released.
  shared_response_set_->detachResponse(this, /*destroying_request=*/true);
  sync_.syncPoint(BeforeMoveRequestSync);
  Server::Admin::RequestPtr request;
  {
    absl::MutexLock lock(mutex_);
    request = std::move(request_);
  }
  request.reset();
  shared_response_set_->finishRequestDestruction();
}

void AdminResponse::getHeaders(HeadersFn fn) {
  auto request_headers = [response = shared_from_this()]() { response->requestHeaders(); };

  // First check for cancelling or termination.
  {
    absl::MutexLock lock(mutex_);
    ASSERT(headers_fn_ == nullptr);
    if (cancelled_) {
      return;
    }
    headers_fn_ = fn;
    if (terminated_ || !opt_admin_) {
      sendErrorLockHeld();
      return;
    }
  }
  server_.dispatcher().post(request_headers);
}

void AdminResponse::nextChunk(BodyFn fn) {
  auto request_next_chunk = [response = shared_from_this()]() { response->requestNextChunk(); };

  // Note the caller may race a call to nextChunk with the server being
  // terminated.
  {
    absl::MutexLock lock(mutex_);
    ASSERT(body_fn_ == nullptr);
    if (cancelled_) {
      return;
    }
    body_fn_ = fn;
    if (terminated_ || !opt_admin_) {
      sendAbortChunkLockHeld();
      return;
    }
  }

  // Note that nextChunk may be called from any thread -- it's the callers choice,
  // including the Envoy main thread, which would occur if the caller initiates
  // the request of a chunk upon receipt of the previous chunk.
  //
  // In that case it may race against the AdminResponse object being deleted,
  // in which case the callbacks, held in a shared_ptr, will be cancelled
  // from the destructor. If that happens *before* we post to the main thread,
  // we will just skip and never call fn.
  server_.dispatcher().post(request_next_chunk);
}

// Called by the user if it is not longer interested in the result of the
// admin request. After calling cancel() the caller must not call nextChunk or
// getHeaders.
void AdminResponse::cancel() {
  absl::MutexLock lock(mutex_);
  cancelled_ = true;
  headers_fn_ = nullptr;
  body_fn_ = nullptr;
}

bool AdminResponse::cancelled() const {
  absl::MutexLock lock(mutex_);
  return cancelled_;
}

// Called from terminateAdminRequests when the Envoy server
// terminates. After this is called, the caller may need to complete the
// admin response, and so calls to getHeader and nextChunk remain valid,
// resulting in 503 and an empty body.
Server::Admin::RequestPtr AdminResponse::terminate() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  // Requests may hold stats, which must be released on the main thread while the server is alive.
  // Once terminated, the response may be released on any thread, even after the server is
  // destroyed, so return the request for the caller to destroy after releasing both mutexes.
  absl::MutexLock lock(mutex_);
  if (!terminated_) {
    terminated_ = true;
    sendErrorLockHeld();
    sendAbortChunkLockHeld();
    return std::move(request_);
  }
  return nullptr;
}

void AdminResponse::requestHeaders() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  {
    absl::MutexLock lock(mutex_);
    if (cancelled_ || terminated_) {
      return;
    }
  }
  Server::AdminFilter filter(*opt_admin_);
  filter.decodeHeaders(*request_headers_, false);
  request_ = opt_admin_->makeRequest(filter);
  code_ = request_->start(*response_headers_);
  {
    absl::MutexLock lock(mutex_);
    if (headers_fn_ == nullptr || cancelled_) {
      return;
    }
    Server::Utility::populateFallbackResponseHeaders(code_, *response_headers_);
    headers_fn_(code_, *response_headers_);
    headers_fn_ = nullptr;
  }
}

void AdminResponse::requestNextChunk() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();
  {
    absl::MutexLock lock(mutex_);
    if (cancelled_ || terminated_ || !more_data_) {
      return;
    }
  }
  ASSERT(response_.length() == 0);
  more_data_ = request_->nextChunk(response_);
  {
    absl::MutexLock lock(mutex_);
    if (sent_end_stream_ || cancelled_) {
      return;
    }
    sent_end_stream_ = !more_data_;
    body_fn_(response_, more_data_);
    ASSERT(response_.length() == 0);
    body_fn_ = nullptr;
  }
}

void AdminResponse::sendAbortChunkLockHeld() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
  if (!sent_end_stream_ && body_fn_ != nullptr) {
    response_.drain(response_.length());
    body_fn_(response_, false);
    sent_end_stream_ = true;
  }
  body_fn_ = nullptr;
}

void AdminResponse::sendErrorLockHeld() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
  if (headers_fn_ != nullptr) {
    code_ = Http::Code::InternalServerError;
    Server::Utility::populateFallbackResponseHeaders(code_, *response_headers_);
    headers_fn_(code_, *response_headers_);
    headers_fn_ = nullptr;
  }
}

void AdminResponse::PtrSet::terminateAdminRequests() {
  ASSERT_IS_MAIN_OR_TEST_THREAD();

  // Destroy terminated requests after releasing mutex_, since a request destructor may drop the
  // last reference to another AdminResponse and reenter detachResponse(). Destroy them before
  // waiting for already-detached request destruction, in case a detached destructor waits for
  // cleanup of one of the collected requests.
  std::vector<Server::Admin::RequestPtr> requests_to_destroy;
  {
    absl::MutexLock lock(mutex_);
    accepting_admin_requests_ = false;
    requests_to_destroy.reserve(response_set_.size());
    for (AdminResponse* response : response_set_) {
      // Consider the possibility of response being deleted due to its creator
      // dropping its last reference right here. From its destructor it will call
      // detachResponse(), which is mutex-ed against this loop, so before the
      // memory becomes invalid, the call to terminate will complete.
      if (Server::Admin::RequestPtr request = response->terminate()) {
        requests_to_destroy.push_back(std::move(request));
      }
    }
    response_set_.clear();
  }
  requests_to_destroy.clear();

  sync_.syncPoint(BeforeWaitForRequestDestructionSync);
  absl::MutexLock lock(mutex_);
  mutex_.Await(absl::Condition(this, &PtrSet::noActiveRequestDestructions));
}

void AdminResponse::PtrSet::attachResponse(AdminResponse* response) {
  Server::Admin::RequestPtr request_to_destroy;
  {
    absl::MutexLock lock(mutex_);
    if (accepting_admin_requests_) {
      response_set_.insert(response);
    } else {
      request_to_destroy = response->terminate();
    }
  }
}

void AdminResponse::PtrSet::detachResponse(AdminResponse* response, bool destroying_request) {
  absl::MutexLock lock(mutex_);
  response_set_.erase(response);
  if (destroying_request) {
    ++active_request_destructions_;
  }
}

void AdminResponse::PtrSet::finishRequestDestruction() {
  absl::MutexLock lock(mutex_);
  ASSERT(active_request_destructions_ > 0);
  --active_request_destructions_;
}

} // namespace Envoy
