#pragma once

#include <cstdint>

#include "source/common/coroutine/task.h"
#include "source/extensions/filters/http/ai_protocol_manager/chain_writer.h"
#include "source/extensions/filters/http/ai_protocol_manager/payload_reader.h"

#include "absl/status/status.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

// Helper coroutine that reads `[offset, offset + length)` from `source` in bounded chunks and
// injects them into `writer`. Both `source` and `writer` must outlive the returned Task until it
// completes (including after cancellation) or is destroyed unstarted.
//
// Each iteration reads up to `ChainWriter::WriteChunkSize` bytes before passing them to `writer`,
// so one extra read chunk may be held in memory if the filter chain is already above its write
// high watermark; this is acceptable under Envoy's soft watermark semantics.
Coroutine::Task<absl::Status> streamPayload(PayloadReader& source, uint64_t offset, uint64_t length,
                                            ChainWriter& writer);

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
