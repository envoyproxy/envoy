#pragma once

#include <memory>
#include <stack>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "envoy/buffer/buffer.h"
#include "envoy/extensions/filters/http/mcp/v3/mcp.pb.h"

#include "source/common/common/logger.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/filters/common/mcp/constants.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Mcp {

using namespace Filters::Common::Mcp::McpConstants;

/**
 * Configuration for MCP field extraction
 */
class McpParserConfig {
public:
  struct FieldRequirements {
    std::vector<std::string> required;
    std::vector<std::string> optional;
  };

  // Rule for extracting a specific attribute from the JSON payload.
  struct AttributeExtractionRule {
    // JSON path to extract (e.g., "params.name", "params.uri").
    std::string path;

    AttributeExtractionRule(const std::string& p) : path(p) {}
  };

  // Method config entry for user-configured rules
  struct MethodConfigEntry {
    std::string method_pattern; // Method pattern (exact or with trailing "*" for prefix)
    std::string group;          // Group name, empty means use built-in
    std::vector<AttributeExtractionRule> extraction_rules;
  };

  // Create from proto configuration
  static McpParserConfig
  fromProto(const envoy::extensions::filters::http::mcp::v3::ParserConfig& proto);

  // Get extraction policy for a specific method
  const std::vector<AttributeExtractionRule>& getFieldsForMethod(const std::string& method) const;

  // Get merged requirements for a specific method (global + method-specific).
  const FieldRequirements& getFieldRequirementsForMethod(const std::string& method) const;

  // Add method configuration
  void addMethodConfig(absl::string_view method, std::vector<AttributeExtractionRule> fields);

  // Global fields to always extract
  const absl::flat_hash_set<std::string>& getAlwaysExtract() const { return always_extract_; }

  // Get all registered method fields for all methods
  const absl::flat_hash_map<std::string, std::vector<AttributeExtractionRule>>&
  getAllMethodFields() const {
    return method_fields_;
  }

  // Security configuration
  bool rejectDuplicateKeys() const { return reject_duplicate_keys_; }
  void setRejectDuplicateKeys(bool v) { reject_duplicate_keys_ = v; }

  // Get the group metadata key (empty if disabled)
  const std::string& groupMetadataKey() const { return group_metadata_key_; }

  // Get the method group for a given method name
  // Returns the group name based on user config first, then built-in groups
  std::string getMethodGroup(const std::string& method) const;

  // Create default config (minimal extraction)
  static McpParserConfig createDefault();

  // Get the attribute path corresponding to Mcp-Name for a method.
  // Returns empty when the method has no name-like attribute.
  static absl::string_view getNameAttributePath(const absl::string_view method);

private:
  void initializeDefaults();
  std::string getBuiltInMethodGroup(const std::string& method) const;
  void buildFieldRequirements();
  void buildMethodRequirements(const std::vector<AttributeExtractionRule>& method_fields,
                               FieldRequirements& requirements) const;

  // Per-method field policies
  absl::flat_hash_map<std::string, std::vector<AttributeExtractionRule>> method_fields_;

  // User-configured method configs
  std::vector<MethodConfigEntry> method_configs_;

  // Method group configuration
  std::string group_metadata_key_;

  // Global fields to always extract
  absl::flat_hash_set<std::string> always_extract_;

  // Security settings
  bool reject_duplicate_keys_{false};

  FieldRequirements default_requirements_;
  absl::flat_hash_map<std::string, FieldRequirements> method_requirements_;
};

/**
 * MCP JSON field extractor for streaming JSON parsing.
 */
class McpFieldExtractor : public ProtobufUtil::converter::ObjectWriter,
                          public Logger::Loggable<Logger::Id::mcp> {
public:
  McpFieldExtractor(Protobuf::Struct& metadata, const McpParserConfig& config);

  // ObjectWriter implementation
  McpFieldExtractor* StartObject(absl::string_view name) override;
  McpFieldExtractor* EndObject() override;
  McpFieldExtractor* StartList(absl::string_view name) override;
  McpFieldExtractor* EndList() override;
  McpFieldExtractor* RenderString(absl::string_view name, absl::string_view value) override;
  McpFieldExtractor* RenderInt32(absl::string_view name, int32_t value) override;
  McpFieldExtractor* RenderUint32(absl::string_view name, uint32_t value) override;
  McpFieldExtractor* RenderInt64(absl::string_view name, int64_t value) override;
  McpFieldExtractor* RenderUint64(absl::string_view name, uint64_t value) override;
  McpFieldExtractor* RenderDouble(absl::string_view name, double value) override;
  McpFieldExtractor* RenderFloat(absl::string_view name, float value) override;
  McpFieldExtractor* RenderBool(absl::string_view name, bool value) override;
  McpFieldExtractor* RenderNull(absl::string_view name) override;
  McpFieldExtractor* RenderBytes(absl::string_view name, absl::string_view value) override;

  // Check if parsing is complete (root object has closed)
  bool shouldStopParsing() const { return can_stop_parsing_; }

  // Check if duplicate keys were detected
  bool hasDuplicateKeys() const { return has_duplicate_keys_; }

  // Check if a top-level MCP/JSON-RPC key ("jsonrpc" or "method") was seen
  bool hasSeenMcpKey() const { return has_seen_mcp_key_; }

  // Finalize extraction after parsing complete
  void finalizeExtraction();

  // Invalidate any extracted attributes after a parse error (e.g. trailing non-whitespace bytes).
  void invalidate();

  // Check if optional fields are configured for the current method
  bool hasOptionalFields();

  // Check if all required fields have been collected
  bool hasAllRequiredFields();

  // MCP validation getters
  bool isValidMcp() const { return is_valid_mcp_; }
  bool isResponse() const { return !has_method_ && (has_result_ || has_error_); }
  const std::string& getMethod() const { return method_; }

private:
  // Check for duplicate key in current scope. Returns true if key was a duplicate.
  bool checkDuplicateKey(absl::string_view name);

  // Update required/optional field lists once method is known
  void updateFieldRequirements();

  // Verify required fields are present
  bool requiredFieldsCollected() const;

  // Store field in temp storage
  void storeField(absl::string_view name, const Protobuf::Value& value);

  // Copy selected fields from temp to final
  void copySelectedFields();
  void copyFieldByPath(absl::string_view path);

  // Validate required fields
  void validateRequiredFields();

  // Selective extraction filtering helpers
  bool matchesTargetPrefix(const std::vector<std::string>& target_segments, absl::string_view leaf,
                           size_t len) const;
  bool isPathInteresting(absl::string_view leaf = {}) const;
  const std::string* findExactTargetPath(absl::string_view leaf = {}) const;
  void updateActiveTargetPaths();

  struct TargetPathInfo {
    std::string path;
    std::vector<std::string> segments;
  };
  std::vector<TargetPathInfo> active_target_paths_;

  Protobuf::Struct temp_storage_;   // Store all fields temporarily
  Protobuf::Struct& root_metadata_; // Final filtered metadata
  const McpParserConfig& config_;

  // Stack for building temp storage
  struct NestedContext {
    Protobuf::Struct* struct_ptr;
    std::string field_name;
  };
  std::stack<NestedContext> context_stack_;

  // Current path tracking: one frame per open object (root and empty-key
  // objects included), so StartObject/EndObject always pair up. Each frame
  // stores the segment count to restore on EndObject.
  struct PathFrame {
    size_t segments_size_before;
  };
  std::vector<PathFrame> path_stack_;

  // Track collected target paths (canonical dot-joined config strings, inserted
  // only on exact segment-by-segment matches against active_target_paths_).
  absl::flat_hash_set<std::string> collected_fields_;
  absl::flat_hash_set<std::string> extracted_fields_;

  // MCP state
  std::string method_;
  bool is_valid_mcp_{false};
  bool has_jsonrpc_{false};
  bool has_method_{false};
  bool has_result_{false};
  bool has_error_{false};

  // Parsing completion state
  bool can_stop_parsing_{false};
  bool finalized_{false};

  // Duplicate key detection
  struct ScopeFrame {
    bool is_object;
    absl::flat_hash_set<std::string> keys;
  };
  bool has_duplicate_keys_{false};
  bool has_seen_mcp_key_{false};
  std::vector<ScopeFrame> scope_stack_;

  // Validation
  std::vector<std::string> missing_required_fields_;

  int depth_{0};
  int array_depth_{0};

  // Performance optimization caches
  std::vector<std::string> current_path_segments_;
  size_t fields_needed_{0};
  size_t required_fields_needed_{0};
  size_t fields_collected_count_{0};
  bool fields_needed_updated_{false};
  bool is_notification_{false};
  bool has_optional_fields_{false};
  int params_depth_{0}; // Depth when we entered "params" object (0 = not in params)

  std::vector<std::string> required_fields_;
  std::vector<std::string> optional_fields_;
};

/**
 * MCP JSON parser with selective field extraction
 */
class McpJsonParser : public Logger::Loggable<Logger::Id::mcp> {
public:
  // Constructor with optional config (defaults to minimal extraction)
  explicit McpJsonParser(const McpParserConfig& config = McpParserConfig::createDefault());

  // Parse a chunk of JSON data
  absl::Status parse(absl::string_view data);

  // Finish parsing
  absl::Status finishParse();

  // Check if this is a valid MCP request
  bool isValidMcpRequest() const;

  // Check if parsing is complete (root JSON object has closed)
  bool isParsingComplete() const { return extractor_ && extractor_->shouldStopParsing(); }

  // Check if optional fields are configured for the current method
  bool hasOptionalFields();

  // Check if duplicate keys were detected
  bool hasDuplicateKeys() const;

  // Check if a top-level MCP/JSON-RPC key ("jsonrpc" or "method") was seen
  bool hasSeenMcpKey() const;

  // Check if all required fields have been collected
  bool hasAllRequiredFields();

  // Check if this is a JSON-RPC response (has result/error, no method).
  bool isResponse() const;

  // Get the method string
  const std::string& getMethod() const;

  // Get the extracted metadata (only contains configured fields)
  const Protobuf::Struct& metadata() const { return metadata_; }

  // Helper to get nested value from metadata
  const Protobuf::Value* getNestedValue(absl::string_view dotted_path) const;

  // Reset parser for reuse
  void reset();

  // Rewrites the MCP request body's `params._meta.traceparent` and
  // `params._meta.tracestate` values with `new_parent_id` and `new_tracestate`
  // respectively. No-op when either `new_parent_id` or `new_tracestate` is
  // empty.
  static absl::Status rewriteTraceContext(Buffer::Instance& body, absl::string_view new_parent_id,
                                          std::string new_tracestate);

private:
  McpParserConfig config_;
  Protobuf::Struct metadata_;
  std::unique_ptr<McpFieldExtractor> extractor_;
  std::unique_ptr<ProtobufUtil::converter::JsonStreamParser> stream_parser_;
  bool parsing_started_{false};
};

// Compatibility aliases
using JsonPathParser = McpJsonParser;
using FieldExtractorObjectWriter = McpFieldExtractor;
using ParserConfig = McpParserConfig;

} // namespace Mcp
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
