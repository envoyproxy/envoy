#include "source/extensions/filters/http/mcp/mcp_json_parser.h"

#include <algorithm>
#include <cstddef>
#include <optional>

#include "envoy/buffer/buffer.h"

#include "source/common/common/assert.h"
#include "source/common/json/json_sanitizer.h"
#include "source/common/json/wuffs_json/wuffs_json_cursor.h"
#include "source/common/tracing/tracing_validation.h"
#include "source/extensions/tracers/opentelemetry/span_context.h"
#include "source/extensions/tracers/opentelemetry/span_context_extractor.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Mcp {

using namespace Filters::Common::Mcp::McpConstants;
using SpanContext = Envoy::Extensions::Tracers::OpenTelemetry::SpanContext;
using SpanContextExtractor = Envoy::Extensions::Tracers::OpenTelemetry::SpanContextExtractor;

namespace {

struct ByteRange {
  size_t start;
  size_t end;

  size_t size() const { return end - start; }
};

// Streaming Wuffs JSON cursor handler that records the bounds of the string
// values for `params._meta.traceparent` and `params._meta.tracestate`.
class TraceContextLocator : public Json::Wuffs::WuffsJsonCursor::Handler {
public:
  TraceContextLocator()
      : cursor_(*this), meta_path_({{std::string(PARAMS_FIELD)}, {std::string(META_FIELD)}}),
        traceparent_path_({{std::string(PARAMS_FIELD)},
                           {std::string(META_FIELD)},
                           {std::string(TRACEPARENT_FIELD)}}),
        tracestate_path_({{std::string(PARAMS_FIELD)},
                          {std::string(META_FIELD)},
                          {std::string(TRACESTATE_FIELD)}}) {}

  // Feeds all slices to the parser. Does not indicate to the Wuffs parser that
  // the input is complete.
  absl::Status feedSlices(const Buffer::RawSliceVector& slices) {
    for (const Buffer::RawSlice& slice : slices) {
      absl::string_view view(reinterpret_cast<const char*>(slice.mem_), slice.len_);
      RETURN_IF_NOT_OK(cursor_.feed(view, /*closed=*/false));
    }
    return absl::OkStatus();
  }

  const std::optional<ByteRange>& metaRange() const { return meta_range_; }
  const std::optional<ByteRange>& traceparentRange() const { return traceparent_range_; }
  const std::optional<ByteRange>& tracestateRange() const { return tracestate_range_; }

  // Json::Wuffs::WuffsJsonCursor::Handler
  bool openStringCapture(absl::string_view, int, size_t token_start) override {
    if (cursor_.matchesPatternPath(traceparent_path_)) {
      capturing_traceparent_ = true;
      current_start_ = token_start;
    } else if (cursor_.matchesPatternPath(tracestate_path_)) {
      capturing_tracestate_ = true;
      current_start_ = token_start;
    }
    return false;
  }
  bool onStringChunk(absl::string_view, int, absl::string_view) override { return false; }
  void closeStringCapture(absl::string_view, int, size_t token_end) override {
    if (capturing_traceparent_) {
      capturing_traceparent_ = false;
      if (token_end >= current_start_ + 2) {
        traceparent_range_ = ByteRange{current_start_ + 1, token_end - 1};
      }
    } else if (capturing_tracestate_) {
      capturing_tracestate_ = false;
      if (token_end >= current_start_ + 2) {
        tracestate_range_ = ByteRange{current_start_ + 1, token_end - 1};
      }
    }
  }
  absl::Status onKey(absl::string_view, int, size_t) override { return absl::OkStatus(); }
  absl::Status onNumber(absl::string_view, absl::string_view, int, size_t, size_t) override {
    return absl::OkStatus();
  }
  absl::Status onBoolean(absl::string_view, bool, int, size_t, size_t) override {
    return absl::OkStatus();
  }
  void onNull(absl::string_view, int, size_t, size_t) override {}
  void onContainerOpen(absl::string_view, bool is_dict, int depth, size_t token_start) override {
    if (is_dict && cursor_.matchesContainerPatternPath(meta_path_)) {
      meta_depth_ = depth;
      current_meta_start_ = token_start;
    }
  }
  void onContainerClose(int depth, size_t token_end) override {
    if (meta_depth_.has_value() && depth == *meta_depth_) {
      meta_depth_.reset();
      if (token_end >= current_meta_start_ + 2) {
        meta_range_ = ByteRange{current_meta_start_ + 1, token_end - 1};
      }
    }
  }

private:
  Json::Wuffs::WuffsJsonCursor cursor_;
  std::vector<Json::Wuffs::WuffsJsonCursor::PatternSegment> meta_path_, traceparent_path_,
      tracestate_path_;
  std::optional<int> meta_depth_;
  bool capturing_traceparent_{false}, capturing_tracestate_{false};
  size_t current_meta_start_{0}, current_start_{0};
  std::optional<ByteRange> meta_range_, traceparent_range_, tracestate_range_;
};

struct BufferEdit {
  ByteRange target;    // The range of bytes to rewrite.
  std::string content; // The new bytes that will replace the bytes at `target`.
};

// Stable-sorts the given `edits` by start position, then applies each edit to
// `body`. Rewrites without explicitly linearizing the buffer. Moves each
// `BufferEdit` in `edits`.
absl::Status rewriteBuffer(Buffer::Instance& body, absl::Span<BufferEdit> edits) {
  // We want to apply replacements to `body` left to right.
  absl::c_stable_sort(edits, [](const BufferEdit& a, const BufferEdit& b) {
    return a.target.start < b.target.start;
  });
  // If the edit is not within bounds, there's a bug in `TraceContextLocator` or
  // `rewriteTraceContext()`.
  ASSERT(absl::c_all_of(edits, [body_length = body.length()](const BufferEdit& edit) {
    return edit.target.end <= body_length;
  }));

  Buffer::OwnedImpl rewritten;
  size_t cursor = 0;
  for (BufferEdit& edit : edits) {
    // Determine how many unvisited bytes precede the edit target.
    const size_t num_bytes_before_target = edit.target.start - cursor;
    ASSERT(num_bytes_before_target <= body.length());
    cursor = edit.target.end;
    // Move the untargeted bytes to the new buffer.
    rewritten.move(body, num_bytes_before_target);
    // Move the replacement bytes to the new buffer.
    rewritten.add(std::move(edit.content));
    // Skip the target bytes in `body`.
    body.drain(edit.target.size());
  }
  // Move any leftover bytes to the new buffer.
  rewritten.move(body);
  ASSERT(body.length() == 0);
  body.move(rewritten);
  return absl::OkStatus();
}

} // namespace

void McpParserConfig::addMethodConfig(absl::string_view method,
                                      std::vector<AttributeExtractionRule> fields) {
  const std::string method_key(method);
  method_fields_[method_key] = std::move(fields);
  buildFieldRequirements();
}

void McpParserConfig::initializeDefaults() {
  // Always extract core JSON-RPC fields
  always_extract_.insert("jsonrpc");
  always_extract_.insert("method");
  always_extract_.insert("id");

  // Tools
  addMethodConfig(Methods::TOOLS_CALL, {AttributeExtractionRule(std::string(Paths::PARAMS_NAME))});

  // Resources.
  addMethodConfig(Methods::RESOURCES_LIST, {});
  addMethodConfig(Methods::RESOURCES_READ,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_URI))});
  addMethodConfig(Methods::RESOURCES_SUBSCRIBE,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_URI))});
  addMethodConfig(Methods::RESOURCES_UNSUBSCRIBE,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_URI))});

  // Prompts.
  addMethodConfig(Methods::PROMPTS_LIST, {});
  addMethodConfig(Methods::PROMPTS_GET, {AttributeExtractionRule(std::string(Paths::PARAMS_NAME))});

  // Completion.
  addMethodConfig(Methods::COMPLETION_COMPLETE,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_REF))});

  // Logging
  addMethodConfig(Methods::LOGGING_SET_LEVEL,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_LEVEL))});

  // Lifecycle
  addMethodConfig(Methods::INITIALIZE,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_PROTOCOL_VERSION)),
                   AttributeExtractionRule(std::string(Paths::PARAMS_CLIENT_INFO_NAME))});

  // Discovery.
  addMethodConfig(Methods::SERVER_DISCOVER, {});

  // Subscriptions.
  addMethodConfig(Methods::SUBSCRIPTIONS_LISTEN, {});

  // Tasks.
  addMethodConfig(Methods::TASKS_GET,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_TASK_ID))});
  addMethodConfig(Methods::TASKS_UPDATE,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_TASK_ID))});
  addMethodConfig(Methods::TASKS_CANCEL,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_TASK_ID))});

  // Notifications.
  addMethodConfig(Methods::NOTIFICATION_INITIALIZED, {});
  addMethodConfig(Methods::NOTIFICATION_CANCELLED,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_REQUEST_ID))});
  addMethodConfig(Methods::NOTIFICATION_PROGRESS,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_PROGRESS_TOKEN)),
                   AttributeExtractionRule(std::string(Paths::PARAMS_PROGRESS))});
  addMethodConfig(Methods::NOTIFICATION_MESSAGE,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_LEVEL))});
  addMethodConfig(Methods::NOTIFICATION_ROOTS_LIST_CHANGED, {});
  addMethodConfig(Methods::NOTIFICATION_RESOURCES_LIST_CHANGED, {});
  addMethodConfig(Methods::NOTIFICATION_RESOURCES_UPDATED,
                  {AttributeExtractionRule(std::string(Paths::PARAMS_URI))});
  addMethodConfig(Methods::NOTIFICATION_TOOLS_LIST_CHANGED, {});
  addMethodConfig(Methods::NOTIFICATION_PROMPTS_LIST_CHANGED, {});
}

McpParserConfig
McpParserConfig::fromProto(const envoy::extensions::filters::http::mcp::v3::ParserConfig& proto) {
  McpParserConfig config;

  config.always_extract_.insert("jsonrpc");
  config.always_extract_.insert("method");
  config.initializeDefaults();

  config.group_metadata_key_ = proto.group_metadata_key();

  // Process method-specific configs (for both extraction rules and group overrides)
  for (const auto& method_proto : proto.methods()) {
    MethodConfigEntry entry;
    entry.method_pattern = method_proto.method();
    entry.group = method_proto.group();

    for (const auto& extraction_rule_proto : method_proto.extraction_rules()) {
      entry.extraction_rules.emplace_back(extraction_rule_proto.path());
    }

    config.method_configs_.push_back(std::move(entry));

    // Also update method_fields_ for extraction rules (for backward compatibility)
    if (!method_proto.extraction_rules().empty()) {
      std::vector<AttributeExtractionRule> extraction_rules;
      for (const auto& rule_proto : method_proto.extraction_rules()) {
        extraction_rules.emplace_back(rule_proto.path());
      }
      config.addMethodConfig(method_proto.method(), std::move(extraction_rules));
    }
  }

  config.buildFieldRequirements();
  return config;
}

McpParserConfig McpParserConfig::createDefault() {
  McpParserConfig config;
  config.initializeDefaults();
  config.buildFieldRequirements();
  return config;
}

const std::vector<McpParserConfig::AttributeExtractionRule>&
McpParserConfig::getFieldsForMethod(const std::string& method) const {
  static const std::vector<AttributeExtractionRule> empty;
  auto it = method_fields_.find(method);
  return (it != method_fields_.end()) ? it->second : empty;
}

absl::string_view McpParserConfig::getNameAttributePath(absl::string_view method) {
  using namespace Methods;
  using namespace Paths;

  if (method == TOOLS_CALL || method == PROMPTS_GET) {
    return PARAMS_NAME;
  }

  if (method == RESOURCES_READ) {
    return PARAMS_URI;
  }

  if (method == TASKS_GET || method == TASKS_UPDATE || method == TASKS_CANCEL) {
    return PARAMS_TASK_ID;
  }

  return "";
}

const McpParserConfig::FieldRequirements&
McpParserConfig::getFieldRequirementsForMethod(const std::string& method) const {
  auto it = method_requirements_.find(method);
  if (it != method_requirements_.end()) {
    return it->second;
  }
  return default_requirements_;
}

std::string McpParserConfig::getMethodGroup(const std::string& method) const {
  // Check user-configured rules first (exact match only)
  for (const auto& entry : method_configs_) {
    if (method == entry.method_pattern && !entry.group.empty()) {
      return entry.group;
    }
  }

  // Fall back to built-in groups
  return getBuiltInMethodGroup(method);
}

std::string McpParserConfig::getBuiltInMethodGroup(const std::string& method) const {
  using namespace Methods;
  using namespace MethodGroups;

  // Lifecycle methods
  if (method == INITIALIZE || method == NOTIFICATION_INITIALIZED || method == PING) {
    return std::string(LIFECYCLE);
  }

  // Discovery methods
  if (method == SERVER_DISCOVER) {
    return std::string(DISCOVERY);
  }

  // Subscription methods
  if (method == SUBSCRIPTIONS_LISTEN) {
    return std::string(SUBSCRIPTION);
  }

  // Task methods
  if (method == TASKS_GET || method == TASKS_UPDATE || method == TASKS_CANCEL) {
    return std::string(TASK);
  }

  // Tool methods
  if (method == TOOLS_CALL || method == TOOLS_LIST) {
    return std::string(TOOL);
  }

  // Resource methods
  if (method == RESOURCES_READ || method == RESOURCES_LIST || method == RESOURCES_SUBSCRIBE ||
      method == RESOURCES_UNSUBSCRIBE || method == RESOURCES_TEMPLATES_LIST) {
    return std::string(RESOURCE);
  }

  // Prompt methods
  if (method == PROMPTS_GET || method == PROMPTS_LIST) {
    return std::string(PROMPT);
  }

  // Logging
  if (method == LOGGING_SET_LEVEL) {
    return std::string(LOGGING);
  }

  // Sampling
  if (method == SAMPLING_CREATE_MESSAGE) {
    return std::string(SAMPLING);
  }

  // Completion
  if (method == COMPLETION_COMPLETE) {
    return std::string(COMPLETION);
  }

  // General notifications (prefix match, excluding those already categorized)
  if (absl::StartsWith(method, NOTIFICATION_PREFIX)) {
    return std::string(NOTIFICATION);
  }

  return std::string(UNKNOWN);
}

void McpParserConfig::buildFieldRequirements() {
  buildMethodRequirements({}, default_requirements_);

  method_requirements_.clear();
  method_requirements_.reserve(method_fields_.size());
  for (const auto& entry : method_fields_) {
    FieldRequirements requirements;
    buildMethodRequirements(entry.second, requirements);
    method_requirements_.emplace(entry.first, std::move(requirements));
  }
}

void McpParserConfig::buildMethodRequirements(
    const std::vector<AttributeExtractionRule>& method_fields,
    FieldRequirements& requirements) const {
  requirements.required.clear();
  requirements.optional.clear();

  absl::flat_hash_set<std::string> required_set;

  // All method-specific extraction rules are required.
  for (const auto& field : method_fields) {
    if (required_set.insert(field.path).second) {
      requirements.required.push_back(field.path);
    }
  }

  if (!required_set.contains(Paths::PARAMS_META)) {
    requirements.optional.push_back(std::string(Paths::PARAMS_META));
  }
}

// McpFieldExtractor implementation
McpFieldExtractor::McpFieldExtractor(Protobuf::Struct& metadata, const McpParserConfig& config)
    : root_metadata_(metadata), config_(config) {
  // Start with temp storage
  context_stack_.push({&temp_storage_, ""});

  // Pre-calculate total fields needed for field tracking
  required_fields_needed_ = config_.getAlwaysExtract().size();
  fields_needed_ = required_fields_needed_;

  updateActiveTargetPaths();
}

void McpFieldExtractor::updateActiveTargetPaths() {
  active_target_paths_.clear();
  absl::flat_hash_set<std::string> paths;

  for (const auto& field : config_.getAlwaysExtract()) {
    paths.insert(field);
  }
  paths.insert(std::string(Paths::PARAMS_META));

  // Keep the union of all configured method extraction paths throughout streaming.
  // copySelectedFields() filters down to the final method during finalizeExtraction(),
  // so a later duplicate "method" key still sees fields parsed from earlier "params".
  for (const auto& entry : config_.getAllMethodFields()) {
    for (const auto& rule : entry.second) {
      paths.insert(rule.path);
    }
  }

  active_target_paths_.reserve(paths.size());
  for (const auto& p : paths) {
    active_target_paths_.push_back({p, absl::StrSplit(p, '.')});
  }
}

bool McpFieldExtractor::matchesTargetPrefix(const std::vector<std::string>& target_segments,
                                            absl::string_view leaf, size_t len) const {
  const size_t prefix_len = current_path_segments_.size();
  for (size_t i = 0; i < len; ++i) {
    const absl::string_view seg =
        (i < prefix_len) ? absl::string_view(current_path_segments_[i]) : leaf;
    if (seg != target_segments[i]) {
      return false;
    }
  }
  return true;
}

bool McpFieldExtractor::isPathInteresting(absl::string_view leaf) const {
  const size_t candidate_len = current_path_segments_.size() + (leaf.empty() ? 0 : 1);
  ASSERT(candidate_len > 0);
  for (const auto& info : active_target_paths_) {
    const size_t min_len = std::min(candidate_len, info.segments.size());
    if (matchesTargetPrefix(info.segments, leaf, min_len)) {
      // Matches exact target (candidate_len == target_len), ancestor/prefix of a target
      // (candidate_len < target_len, e.g. ["params"] for ["params", "name"]), or child/descendant
      // of an object target (candidate_len > target_len, e.g. ["params", "ref", "type"] for
      // ["params", "ref"]).
      return true;
    }
  }
  return false;
}

const std::string* McpFieldExtractor::findExactTargetPath(absl::string_view leaf) const {
  const size_t candidate_len = current_path_segments_.size() + (leaf.empty() ? 0 : 1);
  ASSERT(candidate_len > 0);
  for (const auto& info : active_target_paths_) {
    if (info.segments.size() == candidate_len &&
        matchesTargetPrefix(info.segments, leaf, candidate_len)) {
      return &info.path;
    }
  }
  return nullptr;
}

bool McpFieldExtractor::checkDuplicateKey(absl::string_view name) {
  if (container_is_object_.empty() || !container_is_object_.back() || scope_key_sets_.empty()) {
    return false;
  }
  auto& current_scope = scope_key_sets_.back();
  if (!current_scope.insert(std::string(name)).second) {
    has_duplicate_keys_ = true;
    ENVOY_LOG(debug, "duplicate JSON key detected: '{}' at path '{}'", name,
              absl::StrJoin(current_path_segments_, "."));
    return true;
  }
  return false;
}

void McpFieldExtractor::updateValidMcpState() {
  is_valid_mcp_ = has_jsonrpc_ && (has_method_ || has_result_ || has_error_);
}

void McpFieldExtractor::clearTopLevelEnvelopeState(absl::string_view name) {
  if (name == JSONRPC_FIELD) {
    has_jsonrpc_ = false;
  } else if (name == METHOD_FIELD) {
    has_method_ = false;
    method_.clear();
    is_notification_ = false;
    fields_needed_updated_ = false;
  } else if (name == ERROR_FIELD) {
    has_error_ = false;
  }
  updateValidMcpState();
}

void McpFieldExtractor::clearCollectedFieldsForKey(absl::string_view name) {
  if (name.empty() || collected_fields_.empty()) {
    return;
  }
  const std::string key_path =
      current_path_segments_.empty()
          ? std::string(name)
          : absl::StrCat(absl::StrJoin(current_path_segments_, "."), ".", name);
  const std::string prefix = absl::StrCat(key_path, ".");
  for (auto it = collected_fields_.begin(); it != collected_fields_.end();) {
    if (*it == key_path || absl::StartsWith(*it, prefix)) {
      collected_fields_.erase(it++);
    } else {
      ++it;
    }
  }
  fields_collected_count_ = collected_fields_.size();
}

void McpFieldExtractor::renderNonStringValue(absl::string_view name, const Protobuf::Value& value) {
  if (can_stop_parsing_) {
    return;
  }

  const bool is_duplicate = checkDuplicateKey(name);
  if (array_depth_ > 0) {
    return;
  }

  if (is_duplicate && !name.empty()) {
    clearCollectedFieldsForKey(name);
  }

  if (depth_ == 1) {
    clearTopLevelEnvelopeState(name);
  }

  if (!name.empty() && context_stack_.top().struct_ptr != nullptr && isPathInteresting(name)) {
    storeField(name, value);
  }
}

McpFieldExtractor* McpFieldExtractor::StartObject(absl::string_view name) {
  if (can_stop_parsing_) {
    return this;
  }

  // Check for duplicate key in the parent object scope before entering this object.
  const bool is_duplicate = checkDuplicateKey(name);

  // Track object scope even inside arrays so nested duplicate keys are detected.
  container_is_object_.push_back(true);
  scope_key_sets_.emplace_back();

  // Skip arrays for field extraction.
  if (array_depth_ > 0) {
    return this;
  }

  if (is_duplicate && !name.empty()) {
    clearCollectedFieldsForKey(name);
  }

  depth_++;
  // Push for every object, empty key included, so EndObject always pops the
  // matching frame. Otherwise `{"":{}}` would pop its parent's path segment.
  path_stack_.push_back({current_path_segments_.size()});

  if (!name.empty()) {
    // Update current path segments
    current_path_segments_.emplace_back(name);

    // Track when we enter the "params" object (direct child of root)
    if (depth_ == 2 && name == "params") {
      params_depth_ = depth_;
    }

    // Track top-level envelope fields (JSON-RPC requests/responses).
    if (depth_ == 2) {
      if (name == RESULT_FIELD) {
        has_result_ = true;
        updateValidMcpState();
      } else if (name == ERROR_FIELD) {
        has_error_ = true;
        updateValidMcpState();
      } else if (name == JSONRPC_FIELD || name == METHOD_FIELD) {
        clearTopLevelEnvelopeState(name);
      }
    }
  }

  auto* parent = context_stack_.top().struct_ptr;
  bool should_create_node =
      (depth_ == 1) || (parent != nullptr && !name.empty() && isPathInteresting());

  if (parent && !name.empty() && should_create_node) {
    auto& field = (*parent->mutable_fields())[std::string(name)];
    // For last-key-wins: if this is a duplicate object key, clear the old struct
    // so the new object's fields fully replace the previous one.
    if (is_duplicate) {
      field.mutable_struct_value()->Clear();
    }
    auto* nested = field.mutable_struct_value();
    context_stack_.push({nested, std::string(name)});
  } else if (depth_ == 1) {
    // Root object
    context_stack_.push({&temp_storage_, ""});
  } else {
    context_stack_.push({nullptr, std::string(name)});
  }

  return this;
}

McpFieldExtractor* McpFieldExtractor::EndObject() {
  if (can_stop_parsing_) {
    return this;
  }

  if (!container_is_object_.empty() && container_is_object_.back()) {
    container_is_object_.pop_back();
  }
  if (!scope_key_sets_.empty()) {
    scope_key_sets_.pop_back();
  }

  if (array_depth_ > 0) {
    return this;
  }

  if (depth_ > 0) {
    // Before updating path, mark object path as collected for field tracking.
    // This enables extraction rules targeting object paths (e.g., "params.ref") to work
    // with streaming parsing, since objects themselves are not rendered as primitives.
    if (!current_path_segments_.empty() && context_stack_.top().struct_ptr != nullptr) {
      if (const std::string* exact_path = findExactTargetPath(); exact_path != nullptr) {
        if (collected_fields_.insert(*exact_path).second) {
          fields_collected_count_++;
        }
      }
    }

    depth_--;

    // Check if we just exited the "params" object using depth tracking
    if (params_depth_ > 0 && depth_ < params_depth_) {
      params_depth_ = 0; // Reset - we've exited params
    }

    if (!path_stack_.empty()) {
      // Restore the path to what it was before this object's StartObject.
      current_path_segments_.resize(path_stack_.back().segments_size_before);
      path_stack_.pop_back();
    }
    if (context_stack_.size() > 1) {
      context_stack_.pop();
    }
  }

  // When we finish the root object, do selective extraction.
  // Also set can_stop_parsing_ to avoid buffering more data — the root object
  // is complete, so no more top-level fields (jsonrpc, method, id) can appear.
  if (depth_ == 0 && !can_stop_parsing_) {
    finalizeExtraction();
    can_stop_parsing_ = true;
  }

  return this;
}

McpFieldExtractor* McpFieldExtractor::StartList(absl::string_view name) {
  if (can_stop_parsing_) {
    return this;
  }

  const bool is_duplicate = checkDuplicateKey(name);
  container_is_object_.push_back(false);

  if (array_depth_ == 0 && !name.empty()) {
    if (is_duplicate) {
      if (context_stack_.top().struct_ptr != nullptr) {
        context_stack_.top().struct_ptr->mutable_fields()->erase(std::string(name));
      }
      clearCollectedFieldsForKey(name);
    }
    if (depth_ == 1) {
      clearTopLevelEnvelopeState(name);
    }
  }

  array_depth_++;
  return this;
}

McpFieldExtractor* McpFieldExtractor::EndList() {
  if (can_stop_parsing_) {
    return this;
  }

  if (!container_is_object_.empty() && !container_is_object_.back()) {
    container_is_object_.pop_back();
  }
  if (array_depth_ > 0) {
    array_depth_--;
  }
  return this;
}

McpFieldExtractor* McpFieldExtractor::RenderString(absl::string_view name,
                                                   absl::string_view value) {
  if (can_stop_parsing_) {
    return this;
  }

  // Check for duplicate key in current scope
  const bool is_duplicate = checkDuplicateKey(name);
  if (array_depth_ > 0) {
    return this;
  }

  if (is_duplicate && !name.empty()) {
    clearCollectedFieldsForKey(name);
  }

  ENVOY_LOG_MISC(debug, "render string name {} parent path {}, value {}", name,
                 absl::StrJoin(current_path_segments_, "."), value);

  // Check top-level fields for method/response detection
  if (depth_ == 1) {
    if (name == JSONRPC_FIELD) {
      has_jsonrpc_ = (value == JSONRPC_VERSION);
      updateValidMcpState();
    } else if (name == RESULT_FIELD) {
      has_result_ = true;
      updateValidMcpState();
    } else if (name == METHOD_FIELD) {
      has_method_ = true;
      method_ = std::string(value);
      is_notification_ = absl::StartsWith(method_, Methods::NOTIFICATION_PREFIX);
      fields_needed_updated_ = false;
      updateValidMcpState();
    } else if (name == ERROR_FIELD) {
      has_error_ = false;
      updateValidMcpState();
    }
  }

  if (!name.empty() && context_stack_.top().struct_ptr != nullptr && isPathInteresting(name)) {
    // Store in temp storage
    Protobuf::Value proto_value;
    proto_value.set_string_value(value);
    storeField(name, proto_value);
  }

  return this;
}

McpFieldExtractor* McpFieldExtractor::RenderBool(absl::string_view name, bool value) {
  Protobuf::Value proto_value;
  proto_value.set_bool_value(value);
  renderNonStringValue(name, proto_value);
  return this;
}

McpFieldExtractor* McpFieldExtractor::RenderInt32(absl::string_view name, int32_t value) {
  return RenderInt64(name, static_cast<int64_t>(value));
}

McpFieldExtractor* McpFieldExtractor::RenderUint32(absl::string_view name, uint32_t value) {
  return RenderUint64(name, static_cast<uint64_t>(value));
}

McpFieldExtractor* McpFieldExtractor::RenderInt64(absl::string_view name, int64_t value) {
  Protobuf::Value proto_value;
  proto_value.set_number_value(static_cast<double>(value));
  renderNonStringValue(name, proto_value);
  return this;
}

McpFieldExtractor* McpFieldExtractor::RenderUint64(absl::string_view name, uint64_t value) {
  Protobuf::Value proto_value;
  proto_value.set_number_value(static_cast<double>(value));
  renderNonStringValue(name, proto_value);
  return this;
}

McpFieldExtractor* McpFieldExtractor::RenderDouble(absl::string_view name, double value) {
  Protobuf::Value proto_value;
  proto_value.set_number_value(value);
  renderNonStringValue(name, proto_value);
  return this;
}

McpFieldExtractor* McpFieldExtractor::RenderFloat(absl::string_view name, float value) {
  return RenderDouble(name, static_cast<double>(value));
}

McpFieldExtractor* McpFieldExtractor::RenderNull(absl::string_view name) {
  Protobuf::Value proto_value;
  proto_value.set_null_value(Protobuf::NULL_VALUE);
  renderNonStringValue(name, proto_value);
  return this;
}

McpFieldExtractor* McpFieldExtractor::RenderBytes(absl::string_view name, absl::string_view value) {
  return RenderString(name, value);
}

void McpFieldExtractor::storeField(absl::string_view name, const Protobuf::Value& value) {
  ASSERT(!name.empty());
  ASSERT(!context_stack_.empty() && context_stack_.top().struct_ptr != nullptr);

  // Store in nested structure in temp storage
  auto* current = context_stack_.top().struct_ptr;
  (*current->mutable_fields())[std::string(name)] = value;

  // Track exact target matches for field collection without recording arbitrary
  // descendants of object targets (e.g. deeply nested keys inside params._meta).
  if (const std::string* exact_path = findExactTargetPath(name); exact_path != nullptr) {
    if (collected_fields_.insert(*exact_path).second) {
      fields_collected_count_++;
    }
  }
}

void McpFieldExtractor::updateFieldRequirements() {
  if (fields_needed_updated_) {
    return;
  }

  const auto& requirements = config_.getFieldRequirementsForMethod(method_);
  required_fields_ = requirements.required;
  optional_fields_ = requirements.optional;

  required_fields_needed_ = config_.getAlwaysExtract().size() + required_fields_.size();
  fields_needed_ = required_fields_needed_ + optional_fields_.size();

  // Notifications don't have 'id' field, so reduce the expected count
  if (is_notification_) {
    if (required_fields_needed_ > 0) {
      required_fields_needed_--;
    }
    if (fields_needed_ > 0) {
      fields_needed_--;
    }
  }

  has_optional_fields_ = !optional_fields_.empty();
  fields_needed_updated_ = true;
}

bool McpFieldExtractor::requiredFieldsCollected() const {
  // Verify we actually have all required fields (not just the count)
  // Notifications don't have an 'id' field per JSON-RPC spec, so skip it for them
  for (const auto& field : config_.getAlwaysExtract()) {
    if (is_notification_ && field == "id") {
      continue;
    }
    // Responses don't have a "method" field.
    if (!has_method_ && (has_result_ || has_error_) && field == "method") {
      continue;
    }
    if (!collected_fields_.contains(field)) {
      return false;
    }
  }

  // Responses have no method-specific required fields.
  if (!has_method_ && (has_result_ || has_error_)) {
    return true;
  }

  for (const auto& field : required_fields_) {
    if (!collected_fields_.contains(field)) {
      return false;
    }
  }

  return true;
}

void McpFieldExtractor::finalizeExtraction() {
  if (finalized_) {
    return;
  }
  finalized_ = true;

  if (!has_jsonrpc_ || (!has_method_ && !has_result_ && !has_error_)) {
    ENVOY_LOG(debug, "not a valid MCP message");
    is_valid_mcp_ = false;
    return;
  }

  if (!has_method_) {
    // JSON-RPC response: copy only always-extract fields (jsonrpc, id).
    for (const auto& field : config_.getAlwaysExtract()) {
      copyFieldByPath(field);
    }
    return;
  }

  // Copy selected fields from temp to final
  copySelectedFields();

  // Validate required fields
  validateRequiredFields();
}

void McpFieldExtractor::invalidate() {
  is_valid_mcp_ = false;
  has_jsonrpc_ = false;
  has_method_ = false;
  has_result_ = false;
  has_error_ = false;
  is_notification_ = false;
  fields_needed_updated_ = false;
  method_.clear();
  root_metadata_.Clear();
  extracted_fields_.clear();
  missing_required_fields_.clear();
  finalized_ = true;
}

bool McpFieldExtractor::hasOptionalFields() {
  if (!has_method_) {
    return false;
  }
  updateFieldRequirements();
  return has_optional_fields_;
}

bool McpFieldExtractor::hasAllRequiredFields() {
  if (!has_jsonrpc_ || (!has_method_ && !has_result_ && !has_error_)) {
    return false;
  }
  if (!has_method_ && (has_result_ || has_error_)) {
    return requiredFieldsCollected();
  }
  updateFieldRequirements();
  return requiredFieldsCollected();
}

void McpFieldExtractor::copySelectedFields() {
  absl::flat_hash_set<std::string> copied_fields;

  for (const auto& field : config_.getAlwaysExtract()) {
    if (copied_fields.insert(field).second) {
      copyFieldByPath(field);
    }
  }

  // Copy method-specific fields
  const auto& fields = config_.getFieldsForMethod(method_);
  for (const auto& field : fields) {
    if (copied_fields.insert(field.path).second) {
      copyFieldByPath(field.path);
    }
  }

  const std::string meta_field(Paths::PARAMS_META);
  if (copied_fields.insert(meta_field).second) {
    copyFieldByPath(meta_field);
  }
}

void McpFieldExtractor::copyFieldByPath(absl::string_view path) {
  std::vector<absl::string_view> segments = absl::StrSplit(path, '.');

  // Navigate source to find value
  const Protobuf::Struct* current_source = &temp_storage_;
  const Protobuf::Value* value = nullptr;

  for (size_t i = 0; i < segments.size(); ++i) {
    auto it = current_source->fields().find(segments[i]);
    if (it == current_source->fields().end()) {
      return; // Field doesn't exist
    }

    if (i == segments.size() - 1) {
      value = &it->second;
    } else {
      if (!it->second.has_struct_value()) {
        return;
      }
      current_source = &it->second.struct_value();
    }
  }

  if (!value) {
    return;
  }

  // Navigate dest and create nested structure
  Protobuf::Struct* current_dest = &root_metadata_;

  for (size_t i = 0; i < segments.size() - 1; ++i) {
    auto& fields = *current_dest->mutable_fields();
    auto it = fields.find(segments[i]);

    if (it == fields.end() || !it->second.has_struct_value()) {
      current_dest = fields[segments[i]].mutable_struct_value();
    } else {
      current_dest = it->second.mutable_struct_value();
    }
  }

  // Copy the final value
  (*current_dest->mutable_fields())[segments.back()] = *value;
  extracted_fields_.emplace(std::string(path));
}

void McpFieldExtractor::validateRequiredFields() {
  updateFieldRequirements();
  for (const auto& field : required_fields_) {
    if (!extracted_fields_.contains(field)) {
      missing_required_fields_.push_back(field);
      ENVOY_LOG(debug, "missing required field for {}: {}", method_, field);
    }
  }
}

// McpJsonParser implementation
McpJsonParser::McpJsonParser(const McpParserConfig& config) : config_(config) { reset(); }

absl::Status McpJsonParser::parse(absl::string_view data) {
  if (!parsing_started_) {
    extractor_ = std::make_unique<McpFieldExtractor>(metadata_, config_);
    stream_parser_ = std::make_unique<ProtobufUtil::converter::JsonStreamParser>(extractor_.get());
    parsing_started_ = true;
  }

  auto status = stream_parser_->Parse(data);
  ENVOY_LOG(trace, "status ok: {}, {}", status.ok(), status.message());
  if (!status.ok()) {
    extractor_->invalidate();
    return status;
  }
  return status;
}

absl::Status McpJsonParser::finishParse() {
  if (!parsing_started_) {
    return absl::InvalidArgumentError("No data has been parsed");
  }
  ENVOY_LOG(debug, "parser finishParse");
  auto status = stream_parser_->FinishParse();
  if (!status.ok() && extractor_->shouldStopParsing()) {
    extractor_->invalidate();
    return status;
  }
  extractor_->finalizeExtraction();
  return status;
}

bool McpJsonParser::isValidMcpRequest() const { return extractor_ && extractor_->isValidMcp(); }

bool McpJsonParser::isResponse() const { return extractor_ && extractor_->isResponse(); }

bool McpJsonParser::hasOptionalFields() { return extractor_ && extractor_->hasOptionalFields(); }

bool McpJsonParser::hasAllRequiredFields() {
  return extractor_ && extractor_->hasAllRequiredFields();
}

bool McpJsonParser::hasDuplicateKeys() const {
  return extractor_ && extractor_->hasDuplicateKeys();
}

const std::string& McpJsonParser::getMethod() const {
  static const std::string empty;
  return extractor_ ? extractor_->getMethod() : empty;
}

const Protobuf::Value* McpJsonParser::getNestedValue(absl::string_view dotted_path) const {
  if (dotted_path.empty()) {
    return nullptr;
  }

  std::vector<absl::string_view> path = absl::StrSplit(dotted_path, '.');
  const Protobuf::Struct* current = &metadata_;

  for (size_t i = 0; i < path.size(); ++i) {
    auto it = current->fields().find(path[i]);
    if (it == current->fields().end()) {
      return nullptr;
    }

    if (i == path.size() - 1) {
      return &it->second;
    } else {
      if (!it->second.has_struct_value()) {
        return nullptr;
      }
      current = &it->second.struct_value();
    }
  }

  return nullptr;
}

void McpJsonParser::reset() {
  metadata_.Clear();
  stream_parser_.reset();
  extractor_.reset();
  parsing_started_ = false;
}

absl::Status McpJsonParser::rewriteTraceContext(Buffer::Instance& body,
                                                absl::string_view new_parent_id,
                                                std::string new_tracestate) {
  ENVOY_LOG_MISC(debug, "rewriting trace context with new_parent_id {}, new_tracestate {}",
                 new_parent_id, new_tracestate);
  if (new_parent_id.empty()) {
    return absl::OkStatus();
  }
  // Locate the bounds of the traceparent, tracestate, and the entire meta
  // object without linearizing `body`.
  ByteRange meta_range, tp_range;
  std::optional<ByteRange> ts_range;
  {
    TraceContextLocator locator;
    RETURN_IF_NOT_OK(locator.feedSlices(body.getRawSlices()));
    std::optional<ByteRange> maybe_meta_range = locator.metaRange();
    if (!maybe_meta_range.has_value()) {
      return absl::InvalidArgumentError("Failed to find body's params._meta object");
    }
    std::optional<ByteRange> maybe_tp_range = locator.traceparentRange();
    if (!maybe_tp_range.has_value()) {
      return absl::InvalidArgumentError("Failed to parse traceparent from body");
    }
    meta_range = *maybe_meta_range;
    tp_range = *maybe_tp_range;
    ts_range = locator.tracestateRange();
  }

  // The body's traceparent might straddle multiple slices. For simplicity, make
  // a contiguous copy.
  std::array<char, Tracing::W3cTraceConstants::kTraceparentHeaderSize> traceparent;
  if (tp_range.size() != traceparent.size()) {
    return absl::InvalidArgumentError(absl::StrCat("Parsed traceparent of size ", tp_range.size(),
                                                   ", but expected ", traceparent.size()));
  }
  body.copyOut(tp_range.start, tp_range.size(), traceparent.data());

  // Rewrite the body's traceparent with the new parent ID.
  std::string new_traceparent;
  {
    absl::StatusOr<SpanContext> parsed = SpanContextExtractor::parseTraceparent(
        absl::string_view(traceparent.data(), traceparent.size()), /*tracestate=*/"");
    RETURN_IF_NOT_OK(parsed.status());
    parsed->setSpanId(std::string(new_parent_id));
    new_traceparent = SpanContextExtractor::serializeTraceparent(*parsed);
  }

  // Build the sequence of edits that will replace the body's traceparent and
  // optionally its tracestate.
  absl::InlinedVector<BufferEdit, 4> edits;
  edits.push_back({tp_range, std::move(new_traceparent)});

  if (!new_tracestate.empty()) {
    std::string sanitize_buffer;
    const absl::string_view sanitized = Json::sanitize(sanitize_buffer, new_tracestate);
    if (sanitized.data() != new_tracestate.data()) {
      // Note: `sanitize_buffer` may still contain surrounding quotes from JSON serialization;
      // `sanitized` is the unquoted view into it.
      new_tracestate.assign(sanitized.data(), sanitized.size());
    }
    if (ts_range.has_value()) {
      edits.push_back({*ts_range, std::move(new_tracestate)});
    } else {
      edits.push_back({ByteRange{meta_range.end, meta_range.end}, ",\"tracestate\":\""});
      edits.push_back({ByteRange{meta_range.end, meta_range.end}, std::move(new_tracestate)});
      edits.push_back({ByteRange{meta_range.end, meta_range.end}, "\""});
    }
  }

  return rewriteBuffer(body, absl::MakeSpan(edits));
}

} // namespace Mcp
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
