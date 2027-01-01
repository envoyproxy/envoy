#include "source/extensions/filters/http/ai_protocol_manager/schema.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

namespace {

std::string jsonTypeName(const nlohmann::json& json) {
  if (JsonWithExtBuf::isExternalRef(json)) {
    return "external_ref_string";
  }
  switch (json.type()) {
  case nlohmann::json::value_t::null:
    return "null";
  case nlohmann::json::value_t::object:
    return "object";
  case nlohmann::json::value_t::array:
    return "array";
  case nlohmann::json::value_t::string:
    return "string";
  case nlohmann::json::value_t::boolean:
    return "boolean";
  case nlohmann::json::value_t::number_integer:
  case nlohmann::json::value_t::number_unsigned:
    return "integer";
  case nlohmann::json::value_t::number_float:
    return "number";
  case nlohmann::json::value_t::binary:
    return "binary";
  case nlohmann::json::value_t::discarded:
    return "discarded";
  }
  return "unknown";
}

std::string makeChildPath(absl::string_view parent_path, absl::string_view child_key) {
  if (parent_path.empty()) {
    return std::string(child_key);
  }
  return absl::StrCat(parent_path, ".", child_key);
}

std::string makeArrayChildPath(absl::string_view parent_path, size_t index) {
  if (parent_path.empty()) {
    return absl::StrCat("[", index, "]");
  }
  return absl::StrCat(parent_path, "[", index, "]");
}

} // namespace

Schema::Property::Property(std::string n, Schema s, std::vector<std::string> a)
    : name(std::move(n)), schema(std::make_shared<Schema>(std::move(s))), aliases(std::move(a)) {}

Schema::Property::Property(const char* n, Schema s, std::vector<std::string> a)
    : name(n), schema(std::make_shared<Schema>(std::move(s))), aliases(std::move(a)) {}

Schema Schema::string() { return Schema(Type::String); }

Schema Schema::enumString(std::vector<std::string> allowed_values) {
  Schema s(Type::String);
  s.allowed_values_ = std::move(allowed_values);
  return s;
}

Schema Schema::number() { return Schema(Type::Number); }

Schema Schema::integer() { return Schema(Type::Integer); }

Schema Schema::boolean() { return Schema(Type::Boolean); }

Schema Schema::null() { return Schema(Type::Null); }

Schema Schema::any() { return Schema(Type::Any); }

Schema Schema::object(std::initializer_list<Property> properties) {
  Schema s(Type::Object);
  s.properties_ = std::vector<Property>(properties);
  return s;
}

Schema Schema::object(std::vector<Property> properties) {
  Schema s(Type::Object);
  s.properties_ = std::move(properties);
  return s;
}

Schema Schema::array(Schema element_schema) {
  Schema s(Type::Array);
  s.element_schema_ = std::make_shared<Schema>(std::move(element_schema));
  return s;
}

Schema Schema::oneOf(std::initializer_list<Schema> candidates) {
  Schema s(Type::OneOf);
  s.one_of_candidates_ = std::vector<Schema>(candidates);
  return s;
}

Schema Schema::oneOf(std::vector<Schema> candidates) {
  Schema s(Type::OneOf);
  s.one_of_candidates_ = std::move(candidates);
  return s;
}

std::vector<std::string> Schema::offloadableFieldPaths(absl::string_view current_path) const {
  std::vector<std::string> paths;
  if (is_offloadable_) {
    paths.emplace_back(current_path);
  }
  switch (type_) {
  case Type::Object:
    for (const auto& prop : properties_) {
      if (prop.schema != nullptr) {
        std::string child_path = makeChildPath(current_path, prop.name);
        auto sub_paths = prop.schema->offloadableFieldPaths(child_path);
        paths.insert(paths.end(), sub_paths.begin(), sub_paths.end());
      }
    }
    break;
  case Type::Array:
    if (element_schema_ != nullptr) {
      std::string child_path = current_path.empty() ? "[]" : absl::StrCat(current_path, "[]");
      auto sub_paths = element_schema_->offloadableFieldPaths(child_path);
      paths.insert(paths.end(), sub_paths.begin(), sub_paths.end());
    }
    break;
  case Type::OneOf:
    for (const auto& candidate : one_of_candidates_) {
      auto sub_paths = candidate.offloadableFieldPaths(current_path);
      paths.insert(paths.end(), sub_paths.begin(), sub_paths.end());
    }
    break;
  default:
    break;
  }
  return paths;
}

absl::Status Schema::validateString(const nlohmann::json& json, absl::string_view path) const {
  if (JsonWithExtBuf::isExternalRef(json)) {
    if (!is_offloadable_) {
      return absl::InvalidArgumentError(
          absl::StrCat("field '", path, "' cannot be offloaded to external buffer"));
    }
    return absl::OkStatus();
  }
  if (!json.is_string()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "field '", path, "' has invalid type: expected string, got ", jsonTypeName(json)));
  }
  if (!allowed_values_.empty()) {
    const std::string val = json.get<std::string>();
    if (std::find(allowed_values_.begin(), allowed_values_.end(), val) == allowed_values_.end()) {
      return absl::InvalidArgumentError(
          absl::StrCat("field '", path, "' has invalid value: '", val, "'"));
    }
  }
  return absl::OkStatus();
}

absl::Status Schema::validateNumber(const nlohmann::json& json, absl::string_view path) const {
  if (!json.is_number()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "field '", path, "' has invalid type: expected number, got ", jsonTypeName(json)));
  }
  // Values above INT64_MAX are stored unsigned; read them as such so they do
  // not wrap negative.
  double val = 0;
  if (json.is_number_float()) {
    val = json.get<double>();
  } else if (json.is_number_unsigned()) {
    val = static_cast<double>(json.get<uint64_t>());
  } else {
    val = static_cast<double>(json.get<int64_t>());
  }
  if (min_number_.has_value() && val < *min_number_) {
    return absl::InvalidArgumentError(
        absl::StrCat("field '", path, "' value ", val, " is less than minimum ", *min_number_));
  }
  if (max_number_.has_value() && val > *max_number_) {
    return absl::InvalidArgumentError(
        absl::StrCat("field '", path, "' value ", val, " is greater than maximum ", *max_number_));
  }
  return absl::OkStatus();
}

absl::Status Schema::validateInteger(const nlohmann::json& json, absl::string_view path) const {
  if (!json.is_number_integer() && !json.is_number_unsigned()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "field '", path, "' has invalid type: expected integer, got ", jsonTypeName(json)));
  }
  if (json.is_number_unsigned()) {
    // get<int64_t>() would wrap 18446744073709551615 to -1 and pass any maximum.
    // A value above INT64_MAX is over every int64 maximum and under no int64
    // minimum, so it can be decided here.
    const uint64_t uval = json.get<uint64_t>();
    if (uval > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      if (max_integer_.has_value()) {
        return absl::InvalidArgumentError(absl::StrCat("field '", path, "' value ", uval,
                                                       " is greater than maximum ", *max_integer_));
      }
      return absl::OkStatus();
    }
  }
  const int64_t val = json.get<int64_t>();
  if (min_integer_.has_value() && val < *min_integer_) {
    return absl::InvalidArgumentError(
        absl::StrCat("field '", path, "' value ", val, " is less than minimum ", *min_integer_));
  }
  if (max_integer_.has_value() && val > *max_integer_) {
    return absl::InvalidArgumentError(
        absl::StrCat("field '", path, "' value ", val, " is greater than maximum ", *max_integer_));
  }
  return absl::OkStatus();
}

absl::Status Schema::validateBoolean(const nlohmann::json& json, absl::string_view path) const {
  if (!json.is_boolean()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "field '", path, "' has invalid type: expected boolean, got ", jsonTypeName(json)));
  }
  return absl::OkStatus();
}

absl::Status Schema::validateNull(const nlohmann::json& json, absl::string_view path) const {
  if (!json.is_null()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "field '", path, "' has invalid type: expected null, got ", jsonTypeName(json)));
  }
  return absl::OkStatus();
}

absl::Status Schema::validateObject(const nlohmann::json& json, absl::string_view path,
                                    absl::Span<const absl::string_view> supplied) const {
  if (!json.is_object()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "field '", path, "' has invalid type: expected object, got ", jsonTypeName(json)));
  }
  for (const Property& prop : properties_) {
    bool found = absl::c_linear_search(supplied, prop.name);
    auto validate_key = [&](const std::string& key) -> absl::Status {
      auto it = json.find(key);
      if (it == json.end()) {
        return absl::OkStatus();
      }
      found = true;
      if (prop.schema != nullptr) {
        return prop.schema->validate(it.value(), makeChildPath(path, key));
      }
      return absl::OkStatus();
    };

    absl::Status status = validate_key(prop.name);
    if (!status.ok()) {
      return status;
    }
    for (const std::string& alias : prop.aliases) {
      status = validate_key(alias);
      if (!status.ok()) {
        return status;
      }
    }
    if (!found && prop.schema != nullptr && prop.schema->isRequired()) {
      return absl::InvalidArgumentError(
          absl::StrCat("missing required field: ", makeChildPath(path, prop.name)));
    }
  }
  // A property is set by a non-null value in the body or, like a required field, by `supplied`.
  auto is_property_set = [&](absl::string_view prop_name) -> bool {
    if (absl::c_linear_search(supplied, prop_name)) {
      return true;
    }
    auto is_non_null = [&](const std::string& key) -> bool {
      auto it = json.find(key);
      return it != json.end() && !it->is_null();
    };
    for (const Property& prop : properties_) {
      if (prop.name == prop_name) {
        if (is_non_null(prop.name)) {
          return true;
        }
        for (const std::string& alias : prop.aliases) {
          if (is_non_null(alias)) {
            return true;
          }
        }
        return false;
      }
    }
    return is_non_null(std::string(prop_name));
  };
  for (const auto& group : at_most_one_of_) {
    std::vector<std::string> present;
    for (const std::string& prop_name : group) {
      if (is_property_set(prop_name)) {
        present.push_back(prop_name);
      }
    }
    if (present.size() > 1) {
      return absl::InvalidArgumentError(absl::StrCat(
          "field '", path, "' sets mutually exclusive fields: ", absl::StrJoin(present, ", ")));
    }
  }
  for (const auto& group : at_least_one_of_) {
    if (absl::c_none_of(group, is_property_set)) {
      return absl::InvalidArgumentError(absl::StrCat(
          "missing required field: ",
          absl::StrJoin(group, " or ", [&](std::string* out, const std::string& prop_name) {
            absl::StrAppend(out, makeChildPath(path, prop_name));
          })));
    }
  }
  if (!allow_unknown_fields_) {
    for (auto it = json.begin(); it != json.end(); ++it) {
      bool found = false;
      for (const Property& prop : properties_) {
        if (prop.name == it.key() ||
            std::find(prop.aliases.begin(), prop.aliases.end(), it.key()) != prop.aliases.end()) {
          found = true;
          break;
        }
      }
      if (!found) {
        return absl::InvalidArgumentError(
            absl::StrCat("unknown field: ", makeChildPath(path, it.key())));
      }
    }
  }
  return absl::OkStatus();
}

absl::Status Schema::validateArray(const nlohmann::json& json, absl::string_view path) const {
  if (!json.is_array()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "field '", path, "' has invalid type: expected array, got ", jsonTypeName(json)));
  }
  if (min_integer_.has_value() && static_cast<int64_t>(json.size()) < *min_integer_) {
    return absl::InvalidArgumentError(absl::StrCat("field '", path, "' array size ", json.size(),
                                                   " is less than minimum ", *min_integer_));
  }
  if (max_integer_.has_value() && static_cast<int64_t>(json.size()) > *max_integer_) {
    return absl::InvalidArgumentError(absl::StrCat("field '", path, "' array size ", json.size(),
                                                   " is greater than maximum ", *max_integer_));
  }
  if (element_schema_ != nullptr) {
    for (size_t i = 0; i < json.size(); ++i) {
      const std::string child_path = makeArrayChildPath(path, i);
      auto status = element_schema_->validate(json[i], child_path);
      if (!status.ok()) {
        return status;
      }
    }
  }
  return absl::OkStatus();
}

absl::Status Schema::validateOneOf(const nlohmann::json& json, absl::string_view path) const {
  std::vector<std::string> failure_reasons;
  for (const Schema& candidate : one_of_candidates_) {
    auto status = candidate.validate(json, path);
    if (status.ok()) {
      return absl::OkStatus();
    }
    failure_reasons.emplace_back(status.message());
  }
  return absl::InvalidArgumentError(absl::StrCat("field '", path,
                                                 "' did not match any allowed oneof schemas: [",
                                                 absl::StrJoin(failure_reasons, "; "), "]"));
}

absl::Status Schema::validate(const nlohmann::json& json, absl::string_view path,
                              absl::Span<const absl::string_view> supplied) const {
  if (is_nullable_ && json.is_null()) {
    return absl::OkStatus();
  }

  absl::Status status = absl::OkStatus();
  switch (type_) {
  case Type::String:
    status = validateString(json, path);
    break;
  case Type::Number:
    status = validateNumber(json, path);
    break;
  case Type::Integer:
    status = validateInteger(json, path);
    break;
  case Type::Boolean:
    status = validateBoolean(json, path);
    break;
  case Type::Null:
    status = validateNull(json, path);
    break;
  case Type::Any:
    break;
  case Type::Object:
    status = validateObject(json, path, supplied);
    break;
  case Type::Array:
    status = validateArray(json, path);
    break;
  case Type::OneOf:
    status = validateOneOf(json, path);
    break;
  }

  if (!status.ok()) {
    return status;
  }

  if (custom_validator_) {
    auto custom_status = custom_validator_(json);
    if (!custom_status.ok()) {
      return absl::InvalidArgumentError(
          absl::StrCat("field '", path, "' failed validation: ", custom_status.message()));
    }
  }

  return absl::OkStatus();
}

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
