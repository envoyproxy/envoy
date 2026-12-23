#include "source/common/json/json_rpc_field_extractor.h"

#include "source/common/common/assert.h"

#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"

namespace Envoy {
namespace Json {

JsonRpcFieldExtractor::JsonRpcFieldExtractor(Protobuf::Struct& metadata,
                                             const JsonRpcParserConfig& config)
    : root_metadata_(metadata), config_(config) {
  // Start with temp storage
  context_stack_.push({&temp_storage_, nullptr, ""});
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::StartObject(absl::string_view name) {
  checkValidJsonRpc(name);
  if (array_depth_ > 0 || parsing_complete_) {
    return this;
  }

  depth_++;

  if (!name.empty()) {
    path_stack_.push_back(std::string(name));
    // Update cached path
    if (!current_path_cache_.empty()) {
      current_path_cache_ += ".";
    }
    current_path_cache_ += name;
  }

  if (context_stack_.top().is_list()) {
    auto* nested = context_stack_.top().list_ptr->add_values()->mutable_struct_value();
    context_stack_.push({nested, nullptr, ""});
  } else if (context_stack_.top().struct_ptr) {
    if (!name.empty()) {
      auto& field = (*context_stack_.top().struct_ptr->mutable_fields())[std::string(name)];
      // A repeated key replaces the earlier value instead of merging into it (last key wins).
      field.Clear();
      context_stack_.push({field.mutable_struct_value(), nullptr, std::string(name)});
    } else if (depth_ == 1) {
      context_stack_.push({&temp_storage_, nullptr, ""});
    }
  }
  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::EndObject() {
  if (array_depth_ > 0) {
    return this;
  }
  if (depth_ > 0) {
    depth_--;
    if (!path_stack_.empty()) {
      // Update cached path before removing from stack
      size_t last_dot = current_path_cache_.rfind('.');
      if (last_dot != std::string::npos) {
        current_path_cache_.resize(last_dot);
      } else {
        current_path_cache_.clear();
      }
      path_stack_.pop_back();
    }
    if (context_stack_.size() > 1) {
      context_stack_.pop();
    }
  }

  // When we finish the root object, do selective extraction. No more fields can follow it.
  if (depth_ == 0 && !parsing_complete_) {
    finalizeExtraction();
    parsing_complete_ = true;
  }

  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::StartList(absl::string_view name) {
  if (!lists_supported()) {
    array_depth_++;
    return this;
  }

  checkValidJsonRpc(name);

  if (parsing_complete_) {
    return this;
  }

  if (!name.empty()) {
    path_stack_.push_back(std::string(name));
    if (!current_path_cache_.empty()) {
      current_path_cache_ += ".";
    }
    current_path_cache_ += name;
  }

  if (context_stack_.top().is_list()) {
    auto* list = context_stack_.top().list_ptr->add_values()->mutable_list_value();
    context_stack_.push({nullptr, list, ""});
  } else if (context_stack_.top().struct_ptr) {
    auto& field = (*context_stack_.top().struct_ptr->mutable_fields())[std::string(name)];
    // A repeated key replaces the earlier list instead of appending to it (last key wins).
    field.Clear();
    context_stack_.push({nullptr, field.mutable_list_value(), std::string(name)});
  }

  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::EndList() {
  if (!lists_supported()) {
    if (array_depth_ > 0) {
      array_depth_--;
    }
    return this;
  }
  if (!path_stack_.empty() && context_stack_.top().is_list()) {
    size_t last_dot = current_path_cache_.rfind('.');
    if (last_dot != std::string::npos) {
      current_path_cache_.resize(last_dot);
    } else {
      current_path_cache_.clear();
    }
    path_stack_.pop_back();
  }
  if (context_stack_.size() > 1) {
    context_stack_.pop();
  }
  return this;
}

std::string JsonRpcFieldExtractor::buildFullPath(absl::string_view name) const {
  std::string full_path;
  if (!name.empty()) {
    if (!current_path_cache_.empty()) {
      full_path.reserve(current_path_cache_.size() + 1 + name.size());
      full_path = current_path_cache_;
      full_path += ".";
      full_path += name;
    } else {
      full_path = std::string(name);
    }
  } else {
    full_path = current_path_cache_;
  }
  return full_path;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderString(absl::string_view name,
                                                           absl::string_view value) {
  checkValidJsonRpc(name, value);
  if (array_depth_ > 0 || parsing_complete_) {
    return this;
  }
  std::string full_path = buildFullPath(name);
  ENVOY_LOG_MISC(debug, "render string name {} path {}, value {}", name, full_path, value);

  // Store in temp storage
  Protobuf::Value proto_value;
  proto_value.set_string_value(std::string(value));
  storeField(full_path, proto_value);
  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderBool(absl::string_view name, bool value) {
  checkValidJsonRpc(name);
  if (array_depth_ > 0) {
    return this;
  }
  if (parsing_complete_) {
    return this;
  }

  std::string full_path = buildFullPath(name);

  Protobuf::Value proto_value;
  proto_value.set_bool_value(value);
  storeField(full_path, proto_value);
  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderInt32(absl::string_view name, int32_t value) {
  return RenderInt64(name, static_cast<int64_t>(value));
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderUint32(absl::string_view name, uint32_t value) {
  return RenderUint64(name, static_cast<uint64_t>(value));
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderInt64(absl::string_view name, int64_t value) {
  checkValidJsonRpc(name);
  if (array_depth_ > 0) {
    return this;
  }
  if (parsing_complete_) {
    return this;
  }

  std::string full_path = buildFullPath(name);

  Protobuf::Value proto_value;
  proto_value.set_number_value(static_cast<double>(value));
  storeField(full_path, proto_value);
  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderUint64(absl::string_view name, uint64_t value) {
  checkValidJsonRpc(name);
  if (array_depth_ > 0) {
    return this;
  }
  if (parsing_complete_) {
    return this;
  }

  std::string full_path = buildFullPath(name);

  Protobuf::Value proto_value;
  proto_value.set_number_value(static_cast<double>(value));
  storeField(full_path, proto_value);
  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderDouble(absl::string_view name, double value) {
  checkValidJsonRpc(name);

  if (array_depth_ > 0) {
    return this;
  }
  if (parsing_complete_) {
    return this;
  }

  std::string full_path = buildFullPath(name);

  Protobuf::Value proto_value;
  proto_value.set_number_value(value);
  storeField(full_path, proto_value);
  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderFloat(absl::string_view name, float value) {
  return RenderDouble(name, static_cast<double>(value));
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderNull(absl::string_view name) {
  checkValidJsonRpc(name);
  if (array_depth_ > 0) {
    return this;
  }
  if (parsing_complete_) {
    return this;
  }

  std::string full_path = buildFullPath(name);

  Protobuf::Value proto_value;
  proto_value.set_null_value(Protobuf::NULL_VALUE);
  storeField(full_path, proto_value);
  return this;
}

JsonRpcFieldExtractor* JsonRpcFieldExtractor::RenderBytes(absl::string_view name,
                                                          absl::string_view value) {
  return RenderString(name, value);
}

void JsonRpcFieldExtractor::storeField(const std::string& path, const Protobuf::Value& value) {
  if (context_stack_.empty()) {
    return;
  }
  // Store in nested structure in temp storage
  if (context_stack_.top().is_list()) {
    *context_stack_.top().list_ptr->add_values() = value;
  } else if (context_stack_.top().struct_ptr) {
    auto* current = context_stack_.top().struct_ptr;
    size_t last_dot = path.rfind('.');
    std::string field_name = (last_dot != std::string::npos) ? path.substr(last_dot + 1) : path;
    if (!field_name.empty()) {
      (*current->mutable_fields())[field_name] = value;
    }
  }
}

void JsonRpcFieldExtractor::finalizeExtraction() {
  // Valid JSON-RPC message must have jsonrpc and either:
  // - method (for requests)
  // - result or error (for responses)
  if (!has_jsonrpc_ || (!has_method_ && !has_result_ && !has_error_)) {
    ENVOY_LOG(debug, "not a valid {} message", protocolName());
    is_valid_jsonrpc_ = false;
    return;
  }
  is_valid_jsonrpc_ = true;

  if (has_method_) {
    // Copy selected fields from temp to final
    copySelectedFields();
    // Validate required fields
    validateRequiredFields();
  } else if (has_result_ || has_error_) {
    // response: copy jsonrpc, id, result and/or error
    copyFieldByPath("jsonrpc");
    copyFieldByPath("id");
    if (has_result_) {
      copyFieldByPath("result");
    }
    if (has_error_) {
      copyFieldByPath("error");
    }
  }
}

void JsonRpcFieldExtractor::copySelectedFields() {
  for (const auto& field : config_.getAlwaysExtract()) {
    copyFieldByPath(field);
  }

  // Copy method-specific fields
  const auto& fields = config_.getFieldsForMethod(method_);
  for (const auto& field : fields) {
    copyFieldByPath(field.path);
  }
}

void JsonRpcFieldExtractor::copyFieldByPath(const std::string& path) {
  std::vector<std::string> segments = absl::StrSplit(path, '.');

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
      if (it->second.has_list_value()) {
        // if path segment is list but we have more segments, not supported for copy.
        // TODO(tyxia): support list indexing in path.
        return;
      } else if (!it->second.has_struct_value()) {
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
  extracted_fields_.insert(path);
}

void JsonRpcFieldExtractor::validateRequiredFields() {
  const auto& fields = config_.getFieldsForMethod(method_);
  for (const auto& field : fields) {
    if (!extracted_fields_.contains(field.path)) {
      missing_required_fields_.push_back(field.path);
      ENVOY_LOG(debug, "missing required field for {}: {}", method_, field.path);
    }
  }
}

void JsonRpcFieldExtractor::checkValidJsonRpc(absl::string_view name,
                                              std::optional<absl::string_view> value) {
  if (depth_ != 1) {
    return;
  }
  // The whole root object is parsed, so a repeated key is seen again and its last occurrence
  // decides, matching a last-key-wins upstream. A non-string value clears the field.
  if (name == jsonRpcField()) {
    has_jsonrpc_ = value.has_value() && value.value() == jsonRpcVersion();
  } else if (name == methodField()) {
    has_method_ = value.has_value();
    method_ = has_method_ ? std::string(value.value()) : std::string();
    // JSON-RPC 2.0 response.
  } else if (name == "result") {
    has_result_ = true;
  } else if (name == "error") {
    has_error_ = true;
  }

  is_valid_jsonrpc_ = has_jsonrpc_ && (has_method_ || has_result_ || has_error_);
}

} // namespace Json
} // namespace Envoy
