#pragma once

#include <memory>
#include <stack>
#include <string>
#include <string_view>
#include <vector>

#include "source/common/common/logger.h"
#include "source/common/json/json_rpc_parser_config.h"
#include "source/common/protobuf/protobuf.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Json {

/**
 * JsonRpcFieldExtractor extracts specific fields from a JSON-RPC stream into Protobuf metadata.
 * It uses the ObjectWriter interface to handle streaming JSON parsing.
 */
class JsonRpcFieldExtractor : public ProtobufUtil::converter::ObjectWriter,
                              public Logger::Loggable<Logger::Id::json_rpc> {
public:
  JsonRpcFieldExtractor(Protobuf::Struct& metadata, const JsonRpcParserConfig& config);
  ~JsonRpcFieldExtractor() override = default;

  // ProtobufUtil::converter::ObjectWriter implementation
  JsonRpcFieldExtractor* StartObject(absl::string_view name) override;
  JsonRpcFieldExtractor* EndObject() override;
  JsonRpcFieldExtractor* StartList(absl::string_view name) override;
  JsonRpcFieldExtractor* EndList() override;
  JsonRpcFieldExtractor* RenderString(absl::string_view name, absl::string_view value) override;
  JsonRpcFieldExtractor* RenderInt32(absl::string_view name, int32_t value) override;
  JsonRpcFieldExtractor* RenderUint32(absl::string_view name, uint32_t value) override;
  JsonRpcFieldExtractor* RenderInt64(absl::string_view name, int64_t value) override;
  JsonRpcFieldExtractor* RenderUint64(absl::string_view name, uint64_t value) override;
  JsonRpcFieldExtractor* RenderDouble(absl::string_view name, double value) override;
  JsonRpcFieldExtractor* RenderFloat(absl::string_view name, float value) override;
  JsonRpcFieldExtractor* RenderBool(absl::string_view name, bool value) override;
  JsonRpcFieldExtractor* RenderNull(absl::string_view name) override;
  JsonRpcFieldExtractor* RenderBytes(absl::string_view name, absl::string_view value) override;

  /**
   * @return true once the root has closed. Later events are ignored.
   */
  bool isParsingComplete() const { return parsing_complete_; }

  /**
   * Finalizes extraction by moving data from temporary storage to the final metadata struct.
   */
  void finalizeExtraction();

  // Validation getters
  bool isValidJsonRpc() const { return is_valid_jsonrpc_; }
  const std::string& getMethod() const { return method_; }

protected:
  // Stores a field in temporary storage under its key name
  void storeField(absl::string_view name, const Protobuf::Value& value);

  // Data migration helpers
  void copySelectedFields();
  void copyFieldByPath(const std::string& path);

  // Validation
  void validateRequiredFields();

  // Check if it is a valid JSON-RPC request or response.
  void checkValidJsonRpc(absl::string_view name,
                         std::optional<absl::string_view> value = std::nullopt);

  // Protocol-specific interface
  virtual absl::string_view protocolName() const = 0;
  virtual absl::string_view jsonRpcVersion() const = 0;
  virtual absl::string_view jsonRpcField() const = 0;
  virtual absl::string_view methodField() const = 0;
  // NOLINTNEXTLINE(readability-identifier-naming)
  virtual bool lists_supported() const = 0;

  Protobuf::Struct temp_storage_;   // Store all fields temporarily
  Protobuf::Struct& root_metadata_; // Final filtered metadata
  const JsonRpcParserConfig& config_;

  // Context stack for building the temporary Protobuf structure
  struct NestedContext {
    Protobuf::Struct* struct_ptr{nullptr};
    Protobuf::ListValue* list_ptr{nullptr};
    // NOLINTNEXTLINE(readability-identifier-naming)
    bool is_list() const { return list_ptr != nullptr; }
  };
  std::stack<NestedContext> context_stack_;

  // Fields copied to the final metadata
  absl::flat_hash_set<std::string> extracted_fields_;

  // Protocol state
  std::string method_;
  bool is_valid_jsonrpc_{false};
  bool has_jsonrpc_{false};
  bool has_method_{false};
  bool has_result_{false};
  bool has_error_{false};

  // Set once the root closes
  bool parsing_complete_{false};

  // Set when the root is a list (such as a batch) instead of an object. Its contents are skipped
  // and the message is not a valid request.
  bool root_is_list_{false};

  // Set once finalizeExtraction has run, so the fields are copied only once.
  bool finalized_{false};

  // Validation state
  std::vector<std::string> missing_required_fields_;

  int depth_{0};
  int array_depth_{0};
};

} // namespace Json
} // namespace Envoy
