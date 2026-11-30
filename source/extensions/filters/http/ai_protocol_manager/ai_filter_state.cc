#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "envoy/registry/registry.h"
#include "envoy/router/string_accessor.h"

#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/llm_protocol_conversion.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

LLMProtocol LlmProtocolFilterState::read(const StreamInfo::FilterState& filter_state,
                                         absl::string_view key) {
  const auto* object = filter_state.getDataReadOnly<LlmProtocolFilterState>(key);
  return object != nullptr ? object->protocol() : LLMProtocol::Unspecified;
}

std::optional<std::string> LlmProtocolFilterState::serializeAsString() const {
  return std::string(llmProtocolName(protocol_));
}

StreamInfo::FilterState::Object::FieldType
LlmProtocolFilterState::getField(absl::string_view field_name) const {
  if (field_name == "llm_protocol") {
    return llmProtocolName(protocol_);
  }
  return absl::monostate{};
}

LlmBindingObject::LlmBindingObject(absl::string_view value)
    : source_(std::string(value)), binding_(LlmBinding::parse(value)) {}

LlmBindingObject::LlmBindingObject(LlmBindingConstSharedPtr binding)
    : binding_(std::move(binding)) {}

absl::StatusOr<LlmBindingConstSharedPtr>
LlmBindingObject::fromFilterState(const StreamInfo::FilterState& filter_state,
                                  absl::string_view key) {
  const StreamInfo::FilterState::Object* object = filter_state.getDataReadOnlyGeneric(key);
  if (object == nullptr) {
    return nullptr;
  }
  if (const auto* binding = dynamic_cast<const LlmBindingObject*>(object); binding != nullptr) {
    return binding->binding();
  }
  return absl::InvalidArgumentError(
      "the object is not a binding; set the key through its object factory");
}

const LlmBindingRead*
LlmBindingReadObject::fromFilterState(const StreamInfo::FilterState& filter_state) {
  const auto* object =
      filter_state.getDataReadOnly<LlmBindingReadObject>(FilterStateKeys::BindingRead);
  return object != nullptr ? &object->read() : nullptr;
}

StreamInfo::FilterState::Object::FieldType
LlmBindingReadObject::getField(absl::string_view field_name) const {
  if (field_name == "model") {
    if (read_.model.empty()) {
      return absl::monostate{};
    }
    return absl::string_view(read_.model);
  }
  const auto variable = read_.path_variables.find(field_name);
  if (variable == read_.path_variables.end()) {
    return absl::monostate{};
  }
  return absl::string_view(variable->second);
}

std::optional<absl::string_view> stringFromFilterState(const StreamInfo::FilterState& filter_state,
                                                       absl::string_view key) {
  const auto* object = filter_state.getDataReadOnly<Router::StringAccessor>(key);
  if (object == nullptr) {
    return std::nullopt;
  }
  return object->asString();
}

namespace {

StreamInfo::FilterState::Object::FieldType toInt64Field(const std::optional<uint64_t>& value) {
  if (!value.has_value() || *value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return absl::monostate{};
  }
  return static_cast<int64_t>(*value);
}

StreamInfo::FilterState::Object::FieldType toStringField(const std::string& value) {
  if (value.empty()) {
    return absl::monostate{};
  }
  return absl::string_view(value);
}

StreamInfo::FilterState::Object::FieldType toProtocolField(LLMProtocol protocol) {
  if (protocol == LLMProtocol::Unspecified) {
    return absl::monostate{};
  }
  return llmProtocolName(protocol);
}

} // namespace

StreamInfo::FilterState::Object::FieldType
TokenUsageFilterStateObject::getField(absl::string_view field_name) const {
  if (field_name == "input_tokens") {
    return toInt64Field(usage_.input_tokens);
  }
  if (field_name == "output_tokens") {
    return toInt64Field(usage_.output_tokens);
  }
  if (field_name == "total_tokens") {
    return toInt64Field(usage_.total_tokens);
  }
  if (field_name == "cached_input_tokens") {
    return toInt64Field(usage_.cached_input_tokens);
  }
  if (field_name == "cache_creation_input_tokens") {
    return toInt64Field(usage_.cache_creation_input_tokens);
  }
  if (field_name == "tool_use_input_tokens") {
    return toInt64Field(usage_.tool_use_input_tokens);
  }
  if (field_name == "reasoning_tokens") {
    return toInt64Field(usage_.reasoning_tokens);
  }
  if (field_name == "provider_total_tokens") {
    return toInt64Field(usage_.provider_total_tokens);
  }
  if (field_name == "model") {
    return toStringField(usage_.model);
  }
  if (field_name == "llm_protocol") {
    return toProtocolField(usage_.llm_protocol);
  }
  return absl::monostate{};
}

StreamInfo::FilterState::Object::FieldType
RequestInfoFilterStateObject::getField(absl::string_view field_name) const {
  if (field_name == "estimated_input_tokens") {
    return toInt64Field(info_.estimated_input_tokens);
  }
  if (field_name == "max_output_tokens") {
    return toInt64Field(info_.max_output_tokens);
  }
  if (field_name == "model") {
    return toStringField(info_.model);
  }
  if (field_name == "input_llm_protocol") {
    return toProtocolField(info_.input_llm_protocol);
  }
  return absl::monostate{};
}

namespace {

// Builds a protocol object of type T from an LLMProtocol value name. An unknown name yields no
// object, so a typo cannot read as LLM_PROTOCOL_UNSPECIFIED.
template <class T>
std::unique_ptr<StreamInfo::FilterState::Object> protocolFromBytes(absl::string_view data) {
  envoy::type::ai::v3::LLMProtocol protocol;
  if (!envoy::type::ai::v3::LLMProtocol_Parse(data, &protocol)) {
    return nullptr;
  }
  return std::make_unique<T>(protocolFromProto(protocol));
}

// Builds a string object. An empty string yields no object: absence is how "not set" reads.
std::unique_ptr<StreamInfo::FilterState::Object> stringFromBytes(absl::string_view data) {
  if (data.empty()) {
    return nullptr;
  }
  return std::make_unique<Router::StringAccessorImpl>(data);
}

class RequestLlmProtocolObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(FilterStateKeys::LlmProtocolRequest); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return protocolFromBytes<RequestLlmProtocol>(data);
  }
};

REGISTER_FACTORY(RequestLlmProtocolObjectFactory, StreamInfo::FilterState::ObjectFactory);

class ResponseLlmProtocolObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(FilterStateKeys::LlmProtocolResponse); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return protocolFromBytes<ResponseLlmProtocol>(data);
  }
};

REGISTER_FACTORY(ResponseLlmProtocolObjectFactory, StreamInfo::FilterState::ObjectFactory);

// Builds a binding object. Only an empty string yields none: a value that does not parse still
// sets the key, so the request fails where the binding is read rather than going on without it.
std::unique_ptr<StreamInfo::FilterState::Object> bindingFromBytes(absl::string_view data) {
  if (data.empty()) {
    return nullptr;
  }
  return std::make_unique<LlmBindingObject>(data);
}

class RequestBindingObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(FilterStateKeys::BindingRequest); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return bindingFromBytes(data);
  }
};

REGISTER_FACTORY(RequestBindingObjectFactory, StreamInfo::FilterState::ObjectFactory);

class ResponseBindingObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(FilterStateKeys::BindingResponse); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return bindingFromBytes(data);
  }
};

REGISTER_FACTORY(ResponseBindingObjectFactory, StreamInfo::FilterState::ObjectFactory);

class RequestModelObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(FilterStateKeys::ModelRequest); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return stringFromBytes(data);
  }
};

REGISTER_FACTORY(RequestModelObjectFactory, StreamInfo::FilterState::ObjectFactory);

class ResolvedModelObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(FilterStateKeys::ModelResolved); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return stringFromBytes(data);
  }
};

REGISTER_FACTORY(ResolvedModelObjectFactory, StreamInfo::FilterState::ObjectFactory);

class ResolvedTargetObjectFactory : public StreamInfo::FilterState::ObjectFactory {
public:
  std::string name() const override { return std::string(FilterStateKeys::TargetResolved); }
  std::unique_ptr<StreamInfo::FilterState::Object>
  createFromBytes(absl::string_view data) const override {
    return stringFromBytes(data);
  }
};

REGISTER_FACTORY(ResolvedTargetObjectFactory, StreamInfo::FilterState::ObjectFactory);

} // namespace

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
