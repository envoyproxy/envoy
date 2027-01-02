#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "envoy/buffer/buffer.h"

#include "source/common/common/assert.h"
#include "source/common/coroutine/leaf_awaitable.h"
#include "source/common/coroutine/semaphore.h"
#include "source/common/coroutine/status_macros.h"
#include "source/common/coroutine/task.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/cord.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

namespace {

constexpr absl::string_view ExternalBufferErrorPayloadUrl =
    "type.envoyproxy.io/envoy.extensions.filters.http.ai_protocol_manager.external_buffer_error";

} // namespace

absl::Status externalBufferError(absl::string_view message) {
  absl::Status status = absl::DataLossError(message);
  status.SetPayload(ExternalBufferErrorPayloadUrl, absl::Cord{});
  return status;
}

bool isExternalBufferError(const absl::Status& status) {
  return status.GetPayload(ExternalBufferErrorPayloadUrl).has_value();
}
// Bridges a single ExternalBuffer::read() call into a cancellable LeafAwaitable.
//
// ExternalBuffer::read() is single-flight and intentionally non-cancellable (e.g., backing stores
// like file or remote I/O are not easily cancelled, and keeping cancellation out of the
// ExternalBuffer interface simplifies implementations). Because an in-flight read continues past
// coroutine cancellation, onStart() moves the single-flight semaphore `permit` and a
// `std::weak_ptr<PayloadReader>` into the read callback:
//   - `permit` stays held until the underlying read callback fires so a subsequent reader (e.g. on
//     upstream retry) cannot overlap an orphaned read, and is released before `complete()` so an
//     uncontended caller can re-acquire immediately without suspending.
//   - A weak reader reference avoids a strong `PayloadReader <-> ExternalBuffer` cycle while the
//     read is in flight: the caller keeps `PayloadReader` alive while the read Task is active,
//     any other external holder (e.g. retry state) keeps it alive across mid-read cancellation, and
//     dropping the last external holder destroys `ExternalBuffer` immediately to cancel I/O.
class PayloadReader::ReadExternalBuffer
    : public Coroutine::LeafAwaitable<absl::StatusOr<Buffer::InstancePtr>> {
public:
  ReadExternalBuffer(PayloadReader& reader, uint64_t offset, uint64_t length,
                     Coroutine::SemaphoreReservation permit)
      : reader_(reader), offset_(offset), length_(length), permit_(std::move(permit)) {}

protected:
  void onStart() override {
    auto on_read = [this, alive = std::weak_ptr<bool>(alive_),
                    weak_reader = reader_.weak_from_this(), expected_length = length_,
                    permit = std::move(permit_)](ExternalBufferStatus status,
                                                 Buffer::InstancePtr data) mutable {
      absl::StatusOr<Buffer::InstancePtr> result;
      if (status != ExternalBufferStatus::Ok) {
        if (PayloadReaderSharedPtr reader = weak_reader.lock(); reader != nullptr) {
          reader->failed_ = true;
        }
        result = externalBufferError("external buffer read failed");
      } else if (data == nullptr || data->length() != expected_length) {
        // ExternalBuffer's ReadCallback contract guarantees exact-length reads (no short reads).
        if (PayloadReaderSharedPtr reader = weak_reader.lock(); reader != nullptr) {
          reader->failed_ = true;
        }
        result = externalBufferError("external buffer returned invalid chunk");
      } else {
        result = std::move(data);
      }
      permit.release();
      if (!alive.expired()) {
        complete(std::move(result));
      }
    };
    reader_.buffer_->read(offset_, length_, std::move(on_read));
  }

  void onCancel() override { alive_.reset(); }

private:
  PayloadReader& reader_;
  uint64_t offset_;
  uint64_t length_;
  Coroutine::SemaphoreReservation permit_;
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

PayloadReaderSharedPtr PayloadReader::fromInMemory(Buffer::Instance& data) {
  PayloadReaderSharedPtr reader(new PayloadReader());
  reader->total_length_ = data.length();
  reader->in_memory_.move(data);
  return reader;
}

PayloadReaderSharedPtr PayloadReader::fromExternalBuffer(std::shared_ptr<ExternalBuffer> buffer) {
  ASSERT(buffer != nullptr);
  PayloadReaderSharedPtr reader(new PayloadReader());
  reader->total_length_ = buffer->length();
  reader->buffer_ = std::move(buffer);
  reader->read_sem_ = std::make_shared<Coroutine::Semaphore>(1);
  return reader;
}

PayloadReaderSharedPtr PayloadReader::createPendingExternal(uint64_t length) {
  PayloadReaderSharedPtr reader(new PayloadReader());
  reader->total_length_ = length;
  reader->read_sem_ = std::make_shared<Coroutine::Semaphore>(1);
  // Hold the single-flight permit while the external flush is in flight so readers park FIFO on
  // `read_sem_` until completeExternalHandoff() or failExternalHandoff() releases it.
  std::optional<Coroutine::SemaphoreReservation> permit = reader->read_sem_->tryAcquire(1);
  ASSERT(permit.has_value());
  reader->pending_permit_ = std::move(*permit);
  return reader;
}

PayloadReaderSharedPtr PayloadReader::createFailed(uint64_t length) {
  PayloadReaderSharedPtr reader(new PayloadReader());
  reader->total_length_ = length;
  reader->failed_ = true;
  return reader;
}

Coroutine::Task<absl::StatusOr<Buffer::InstancePtr>> PayloadReader::readChunk(uint64_t offset,
                                                                              uint64_t length) {
  if (failed_) {
    co_return externalBufferError("external buffer failed");
  }
  if (offset > total_length_ || length > total_length_ - offset) {
    co_return absl::InvalidArgumentError("payload read range out of bounds");
  }
  if (length == 0) {
    co_return std::make_unique<Buffer::OwnedImpl>();
  }
  if (!pending_permit_.hasPermits() && buffer_ == nullptr) {
    auto data = std::make_unique<Buffer::OwnedImpl>();
    Buffer::ReservationSingleSlice reservation = data->reserveSingleSlice(length);
    in_memory_.copyOut(
        offset, std::span<std::byte>(static_cast<std::byte*>(reservation.slice().mem_), length));
    reservation.commit(length);
    co_return data;
  }

  ASSIGN_OR_CO_RETURN(Coroutine::SemaphoreReservation permit, co_await read_sem_->acquire(1));
  if (failed_) {
    co_return externalBufferError("external buffer failed");
  }

  co_return co_await ReadExternalBuffer(*this, offset, length, std::move(permit));
}

void PayloadReader::completeExternalHandoff(std::shared_ptr<ExternalBuffer> buffer) {
  if (!pending_permit_.hasPermits()) {
    return;
  }
  if (buffer == nullptr || buffer->length() != total_length_) {
    failed_ = true;
    pending_permit_.release();
    return;
  }
  buffer_ = std::move(buffer);
  pending_permit_.release();
}

void PayloadReader::failExternalHandoff() {
  if (!pending_permit_.hasPermits()) {
    return;
  }
  failed_ = true;
  pending_permit_.release();
}

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
