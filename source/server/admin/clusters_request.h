#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "envoy/buffer/buffer.h"
#include "envoy/http/codes.h"
#include "envoy/http/header_map.h"
#include "envoy/server/admin.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/buffer/buffer_impl.h"

namespace Envoy {
namespace Server {

// Streams the text output of /clusters, a few clusters per chunk.
class ClustersRequest : public Admin::Request {
public:
  static constexpr uint64_t DefaultChunkSize = 2 * 1000 * 1000;

  ClustersRequest(const Upstream::ClusterManager& cluster_manager,
                  std::optional<std::string> filter, uint64_t chunk_size = DefaultChunkSize);

  // Admin::Request
  Http::Code start(Http::ResponseHeaderMap& response_headers) override;
  bool nextChunk(Buffer::Instance& response) override;

private:
  const Upstream::ClusterManager& cluster_manager_;
  const std::optional<std::string> filter_;
  const uint64_t chunk_size_;
  // Names rather than references, since clusters can be removed between chunks.
  std::vector<std::string> cluster_names_;
  size_t next_cluster_{0};
  // Holds the error message if the filter is invalid.
  Buffer::OwnedImpl response_;
};

} // namespace Server
} // namespace Envoy
