#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "envoy/extensions/filters/http/proto_message_extraction/v3/config.pb.h"
#include "envoy/extensions/filters/http/proto_message_extraction/v3/config.pb.validate.h"

#include "source/common/protobuf/protobuf.h"
#include "source/extensions/filters/http/proto_message_extraction/extraction_util/proto_extractor_interface.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "grpc_transcoding/type_helper.h"
#include "proto_field_extraction/message_data/message_data.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ProtoMessageExtraction {

using ::Envoy::Protobuf::Type;

using TypeFinder = std::function<const Envoy::Protobuf::Type*(const std::string&)>;

// The extraction results of one stream: the first and the last extracted message of each
// direction.
struct ExtractedMessageResult {
  std::vector<::Envoy::Extensions::HttpFilters::ProtoMessageExtraction::ExtractedMessageMetadata>
      request_data;
  std::vector<::Envoy::Extensions::HttpFilters::ProtoMessageExtraction::ExtractedMessageMetadata>
      response_data;
};

// An extractor is created once per configured gRPC method and is shared by all streams on all
// worker threads, so it must be stateless: it returns the extraction result of a message and the
// caller keeps it for its own stream.
class Extractor {
public:
  virtual ~Extractor() = default;

  // Extract EXTRACT fields on a request message.
  virtual ExtractedMessageMetadata
  processRequest(const Protobuf::field_extraction::MessageData& message) const = 0;

  // Extract EXTRACT fields on a response message.
  virtual ExtractedMessageMetadata
  processResponse(const Protobuf::field_extraction::MessageData& message) const = 0;
};

using ExtractorPtr = std::unique_ptr<Extractor>;

class ExtractorFactory {
public:
  virtual ~ExtractorFactory() = default;

  virtual absl::StatusOr<ExtractorPtr> createExtractor(
      const google::grpc::transcoding::TypeHelper& type_helper, const TypeFinder& type_finder,
      std::string request_type_url, std::string response_type_url,
      const envoy::extensions::filters::http::proto_message_extraction::v3::MethodExtraction&
          method_extraction) const = 0;
};

using ExtractorFactoryPtr = std::unique_ptr<ExtractorFactory>;

} // namespace ProtoMessageExtraction
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
