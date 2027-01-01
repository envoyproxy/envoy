#pragma once

#include <memory>

#include "envoy/extensions/filters/http/proto_message_extraction/v3/config.pb.h"
#include "envoy/extensions/filters/http/proto_message_extraction/v3/config.pb.validate.h"
#include "envoy/http/filter.h"

#include "source/common/protobuf/protobuf.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"
#include "source/extensions/filters/http/grpc_field_extraction/message_converter/message_converter.h"
#include "source/extensions/filters/http/proto_message_extraction/extraction_util/proto_extractor_interface.h"
#include "source/extensions/filters/http/proto_message_extraction/extractor.h"
#include "source/extensions/filters/http/proto_message_extraction/filter_config.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ProtoMessageExtraction {

inline constexpr const char kFilterName[] = "envoy.filters.http.proto_message_extraction";

class Filter : public Envoy::Http::PassThroughFilter,
               Envoy::Logger::Loggable<Envoy::Logger::Id::filter> {
public:
  explicit Filter(FilterConfig& config) : filter_config_(config) {}

  Envoy::Http::FilterHeadersStatus decodeHeaders(Envoy::Http::RequestHeaderMap& headers,
                                                 bool end_stream) override;

  Envoy::Http::FilterDataStatus decodeData(Envoy::Buffer::Instance& data, bool end_stream) override;

  Envoy::Http::FilterHeadersStatus encodeHeaders(Envoy::Http::ResponseHeaderMap& headers,
                                                 bool end_stream) override;

  Envoy::Http::FilterDataStatus encodeData(Envoy::Buffer::Instance& data, bool end_stream) override;

private:
  struct HandleDataStatus {
    explicit HandleDataStatus(Envoy::Http::FilterDataStatus status) : filter_status(status) {}

    // If true, the function has processed at least one message.
    bool got_messages{false};

    // If "got_message" is false, return this filter_status.
    Envoy::Http::FilterDataStatus filter_status;
  };

  HandleDataStatus handleDecodeData(Envoy::Buffer::Instance& data, bool end_stream);

  HandleDataStatus handleEncodeData(Envoy::Buffer::Instance& data, bool end_stream);

  // Set the dynamic metadata for the extraction result of one message. `is_final_message` is true
  // if no more messages follow in that direction.
  void handleRequestExtractionResult(const ExtractedMessageMetadata& result, bool is_final_message);

  void handleResponseExtractionResult(const ExtractedMessageMetadata& result,
                                      bool is_final_message);

  void rejectRequest(Envoy::Grpc::Status::GrpcStatus grpc_status, absl::string_view error_msg,
                     absl::string_view rc_detail);

  void rejectResponse(Envoy::Grpc::Status::GrpcStatus grpc_status, absl::string_view error_msg,
                      absl::string_view rc_detail);

  const FilterConfig& filter_config_;

  // Shared by all streams of the method (see Extractor), so it is only used through its const
  // interface.
  const Extractor* extractor_ = nullptr;

  // The fields extracted from the first message of each direction. Every later message sets them
  // again next to its own, because setDynamicMetadata() replaces the whole `requests` or
  // `responses` value. Null until the first message, and again once the direction has ended.
  std::unique_ptr<Envoy::Protobuf::Struct> first_request_fields_;
  std::unique_ptr<Envoy::Protobuf::Struct> first_response_fields_;

  Envoy::Extensions::HttpFilters::GrpcFieldExtraction::MessageConverterPtr request_msg_converter_ =
      nullptr;

  Envoy::Extensions::HttpFilters::GrpcFieldExtraction::MessageConverterPtr response_msg_converter_ =
      nullptr;

  bool request_extraction_done_ = false;

  bool response_extraction_done_ = false;
};

} // namespace ProtoMessageExtraction
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
