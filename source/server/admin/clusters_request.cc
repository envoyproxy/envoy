#include "source/server/admin/clusters_request.h"

#include <utility>

#include "envoy/admin/v3/clusters.pb.h"

#include "source/common/common/macros.h"
#include "source/common/http/headers.h"
#include "source/common/protobuf/utility.h"
#include "source/server/admin/clusters_handler.h"

#include "absl/strings/str_replace.h"
#include "absl/strings/strip.h"
#include "re2/re2.h"

namespace Envoy {
namespace Server {

ClustersRequest::ClustersRequest(const Upstream::ClusterManager& cluster_manager, Format format,
                                 std::optional<std::string> filter, uint64_t chunk_size)
    : cluster_manager_(cluster_manager), format_(format), filter_(std::move(filter)),
      chunk_size_(chunk_size) {}

Http::Code ClustersRequest::start(Http::ResponseHeaderMap& response_headers) {
  std::optional<re2::RE2> re2_filter;
  if (filter_.has_value() && !filter_->empty()) {
    re2::RE2::Options options;
    options.set_log_errors(false);
    re2_filter.emplace(*filter_, options);
    if (!re2_filter->ok()) {
      response_.add("Invalid re2 regex");
      return Http::Code::BadRequest;
    }
  }

  if (format_ == Format::Json) {
    response_headers.setReferenceContentType(Http::Headers::get().ContentTypeValues.Json);
  }

  // TODO(mattklein123): Add ability to see warming clusters in admin output.
  const auto all_clusters = cluster_manager_.clusters();
  for (const auto& [name, cluster_ref] : all_clusters.active_clusters_) {
    UNREFERENCED_PARAMETER(cluster_ref);
    if (!re2_filter.has_value() || re2::RE2::PartialMatch(name, *re2_filter)) {
      cluster_names_.push_back(name);
    }
  }
  return Http::Code::OK;
}

bool ClustersRequest::nextChunk(Buffer::Instance& response) {
  // If start() failed, the error message is the whole response.
  if (response_.length() > 0) {
    response.move(response_);
    return false;
  }

  // The caller may not have drained the previous chunk, so only count what is added here.
  const uint64_t starting_length = response.length();

  while (next_cluster_ < cluster_names_.size() &&
         response.length() - starting_length < chunk_size_) {
    const auto cluster = cluster_manager_.getActiveCluster(cluster_names_[next_cluster_]);
    ++next_cluster_;
    // The cluster may have been removed since start().
    if (!cluster.has_value()) {
      continue;
    }
    if (format_ == Format::Json) {
      writeClusterAsJson(*cluster, response);
    } else {
      ClustersHandler::writeClusterAsText(*cluster, response);
    }
  }

  const bool more_data = next_cluster_ < cluster_names_.size();
  if (!more_data && format_ == Format::Json) {
    finishJson(response);
  }
  return more_data;
}

void ClustersRequest::writeClusterAsJson(const Upstream::Cluster& cluster,
                                         Buffer::Instance& response) {
  envoy::admin::v3::ClusterStatus cluster_status;
  ClustersHandler::setClusterStatus(cluster, cluster_status);
  const std::string json = MessageUtil::getJsonStringFromMessageOrError(cluster_status, true);

  response.add(json_started_ ? ",\n  " : "{\n \"cluster_statuses\": [\n  ");
  json_started_ = true;
  // Indent the cluster to match its place in the list. Newlines inside JSON strings are escaped.
  response.add(absl::StrReplaceAll(absl::StripSuffix(json, "\n"), {{"\n", "\n  "}}));
}

void ClustersRequest::finishJson(Buffer::Instance& response) {
  // Without clusters, the list is omitted.
  response.add(json_started_ ? "\n ]\n}\n" : "{}\n");
}

} // namespace Server
} // namespace Envoy
