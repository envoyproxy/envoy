#include "source/extensions/http/ai_filters/request_info/extractor.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>

#include "source/extensions/filters/http/ai_protocol_manager/json_readers.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RequestInfo {

using HttpFilters::AiProtocolManager::JsonWithExtBuf;
using HttpFilters::AiProtocolManager::LLMProtocol;
using HttpFilters::AiProtocolManager::MaxSafeCount;
using HttpFilters::AiProtocolManager::MaxStringValueSize;
using HttpFilters::AiProtocolManager::NullPolicy;
using HttpFilters::AiProtocolManager::readArrayLength;
using HttpFilters::AiProtocolManager::readBool;
using HttpFilters::AiProtocolManager::readCount;
using HttpFilters::AiProtocolManager::readCountValue;
using HttpFilters::AiProtocolManager::readObject;
using HttpFilters::AiProtocolManager::readString;

namespace Keys = HttpFilters::AiProtocolManager::Keys;

namespace {

constexpr absl::string_view OutputTypeText = "text";
constexpr absl::string_view OutputTypeJson = "json";
constexpr absl::string_view OutputTypeImage = "image";
constexpr absl::string_view OutputTypeSpeech = "speech";

struct ModalitySignals {
  bool has_image{false};
  bool has_speech{false};
  bool has_text{false};
};

// These APIs document null as "unset", so a null limit is absent, not malformed.
std::optional<uint64_t> readLimit(const nlohmann::json& json, absl::string_view key,
                                  bool& malformed) {
  return readCount(json, key, malformed, NullPolicy::AllowNullAsAbsent);
}

// Proto3 JSON accepts integer fields as either numbers or strings (`"maxOutputTokens": "256"`).
std::optional<uint64_t> readLimitNumberOrString(const nlohmann::json& json, absl::string_view key,
                                                bool& malformed) {
  if (const std::optional<std::string> str = readString(json, key); str.has_value()) {
    uint64_t count = 0;
    if (!absl::SimpleAtoi(*str, &count) || count > MaxSafeCount) {
      malformed = true;
      return std::nullopt;
    }
    return count;
  }
  return readLimit(json, key, malformed);
}

// Normalizes a response format `type` field (`json_schema`, `json_object`, `json`, `text`).
absl::string_view mapFormatType(absl::string_view type) {
  if (absl::EqualsIgnoreCase(type, "json_object") || absl::EqualsIgnoreCase(type, "json_schema") ||
      absl::EqualsIgnoreCase(type, "json")) {
    return OutputTypeJson;
  }
  if (absl::EqualsIgnoreCase(type, "text")) {
    return OutputTypeText;
  }
  return "";
}

// Validates an RFC 6838 MIME type or subtype token (`restricted-name`).
bool isValidMimeName(absl::string_view name) {
  if (name.empty() || !absl::ascii_isalnum(static_cast<unsigned char>(name.front()))) {
    return false;
  }
  constexpr absl::string_view ExtraChars = "!#$&-^_.+";
  for (const char c : name) {
    if (!absl::ascii_isalnum(static_cast<unsigned char>(c)) &&
        ExtraChars.find(c) == absl::string_view::npos) {
      return false;
    }
  }
  return true;
}

// Normalizes a Gemini `responseMimeType` (stripping optional `;...` parameters).
absl::string_view mapMimeType(absl::string_view mime_type) {
  const size_t semicolon = mime_type.find(';');
  if (semicolon != absl::string_view::npos) {
    mime_type = mime_type.substr(0, semicolon);
  }
  mime_type = absl::StripAsciiWhitespace(mime_type);
  const size_t slash = mime_type.find('/');
  if (slash == absl::string_view::npos) {
    return "";
  }
  const absl::string_view type = mime_type.substr(0, slash);
  const absl::string_view subtype = mime_type.substr(slash + 1);
  if (!isValidMimeName(type) || !isValidMimeName(subtype)) {
    return "";
  }
  if ((absl::EqualsIgnoreCase(type, "application") && absl::EqualsIgnoreCase(subtype, "json")) ||
      absl::EndsWithIgnoreCase(subtype, "+json")) {
    return OutputTypeJson;
  }
  if (absl::EqualsIgnoreCase(type, "image")) {
    return OutputTypeImage;
  }
  if (absl::EqualsIgnoreCase(type, "audio")) {
    return OutputTypeSpeech;
  }
  if (absl::EqualsIgnoreCase(type, "text")) {
    return OutputTypeText;
  }
  return "";
}

// Resolves modality array signals alongside an explicit format/MIME output type.
// Non-text modalities (`image`, `speech`) take precedence over format/MIME, which in turn
// refines a generic `text` modality (for example `modalities: ["text"]` with `json_object`).
absl::string_view combineModalitiesAndFormat(const ModalitySignals& modalities,
                                             absl::string_view format_output_type) {
  if (modalities.has_image) {
    return OutputTypeImage;
  }
  if (modalities.has_speech) {
    return OutputTypeSpeech;
  }
  if (!format_output_type.empty()) {
    return format_output_type;
  }
  if (modalities.has_text) {
    return OutputTypeText;
  }
  return "";
}

absl::string_view readFormatObjectType(const nlohmann::json& format_obj, bool& malformed) {
  const std::optional<std::string> type = readString(format_obj, Keys::Type, malformed);
  return type.has_value() ? mapFormatType(*type) : "";
}

enum class ModalityElementPolicy { StringOnly, StringOrProtoEnum };

void recordModalityString(absl::string_view modality, ModalitySignals& signals, bool& malformed) {
  if (modality.size() > MaxStringValueSize) {
    malformed = true;
    return;
  }
  if (absl::EqualsIgnoreCase(modality, "image")) {
    signals.has_image = true;
  } else if (absl::EqualsIgnoreCase(modality, "audio")) {
    signals.has_speech = true;
  } else if (absl::EqualsIgnoreCase(modality, "text")) {
    signals.has_text = true;
  }
}

// Reads a modality array (`modalities`, `responseModalities`, or `response_modalities`). Returns
// std::nullopt when the key is absent, null, or not an array so callers can fall back to an alias.
std::optional<ModalitySignals> readModalitiesArray(const nlohmann::json& json,
                                                   absl::string_view key,
                                                   ModalityElementPolicy policy, bool& malformed) {
  const auto it = json.find(key);
  if (it == json.end() || it->is_null()) {
    return std::nullopt;
  }
  if (!it->is_array()) {
    malformed = true;
    return std::nullopt;
  }
  ModalitySignals signals;
  for (const nlohmann::json& entry : *it) {
    if (entry.is_string()) {
      recordModalityString(entry.get_ref<const std::string&>(), signals, malformed);
      continue;
    }
    if (policy != ModalityElementPolicy::StringOrProtoEnum) {
      malformed = true;
      continue;
    }
    // Gemini Modality proto3 enum values (non-negative int32): TEXT = 1, IMAGE = 2, AUDIO = 3.
    const std::optional<uint64_t> enum_num =
        readCountValue(entry, malformed, std::numeric_limits<int32_t>::max());
    if (!enum_num.has_value()) {
      continue;
    }
    if (*enum_num == 2) {
      signals.has_image = true;
    } else if (*enum_num == 3) {
      signals.has_speech = true;
    } else if (*enum_num == 1) {
      signals.has_text = true;
    }
  }
  return signals;
}

void readCommon(const nlohmann::json& json, RequestAttributes& attrs) {
  if (auto model = readString(json, Keys::Model, attrs.malformed); model.has_value()) {
    attrs.model = std::move(model).value();
  }
  attrs.stream = readBool(json, Keys::Stream, attrs.malformed);
}

void readOpenAiChatCompletions(const nlohmann::json& json, RequestAttributes& attrs) {
  readCommon(json, attrs);
  attrs.max_output_tokens = readLimit(json, Keys::MaxCompletionTokens, attrs.malformed);
  if (!attrs.max_output_tokens.has_value()) {
    attrs.max_output_tokens = readLimit(json, Keys::MaxTokens, attrs.malformed);
  }
  attrs.message_count = readArrayLength(json, Keys::Messages, attrs.malformed);
  attrs.tool_count = readArrayLength(json, Keys::Tools, attrs.malformed);

  const ModalitySignals modalities =
      readModalitiesArray(json, Keys::Modalities, ModalityElementPolicy::StringOnly,
                          attrs.malformed)
          .value_or(ModalitySignals{});
  absl::string_view format_type;
  if (const nlohmann::json* response_format =
          readObject(json, Keys::ResponseFormat, attrs.malformed, NullPolicy::AllowNullAsAbsent);
      response_format != nullptr) {
    format_type = readFormatObjectType(*response_format, attrs.malformed);
  }
  attrs.output_type = std::string(combineModalitiesAndFormat(modalities, format_type));
}

void readOpenAiResponses(const nlohmann::json& json, RequestAttributes& attrs) {
  readCommon(json, attrs);
  attrs.max_output_tokens = readLimit(json, Keys::MaxOutputTokens, attrs.malformed);
  // A string `input`, inline or offloaded, is the shorthand for one user message.
  if (const auto input = json.find(Keys::Input);
      input != json.end() && (input->is_string() || JsonWithExtBuf::isExternalRef(*input))) {
    attrs.message_count = 1;
  } else {
    attrs.message_count = readArrayLength(json, Keys::Input, attrs.malformed);
  }
  attrs.tool_count = readArrayLength(json, Keys::Tools, attrs.malformed);

  if (const nlohmann::json* text =
          readObject(json, Keys::Text, attrs.malformed, NullPolicy::AllowNullAsAbsent);
      text != nullptr) {
    if (const nlohmann::json* format =
            readObject(*text, Keys::Format, attrs.malformed, NullPolicy::AllowNullAsAbsent);
        format != nullptr) {
      attrs.output_type = std::string(readFormatObjectType(*format, attrs.malformed));
    }
  }
}

void readAnthropicMessages(const nlohmann::json& json, RequestAttributes& attrs) {
  readCommon(json, attrs);
  attrs.max_output_tokens = readLimit(json, Keys::MaxTokens, attrs.malformed);
  attrs.message_count = readArrayLength(json, Keys::Messages, attrs.malformed);
  attrs.tool_count = readArrayLength(json, Keys::Tools, attrs.malformed);

  const nlohmann::json* format = nullptr;
  if (const nlohmann::json* output_config =
          readObject(json, Keys::OutputConfig, attrs.malformed, NullPolicy::AllowNullAsAbsent);
      output_config != nullptr) {
    format =
        readObject(*output_config, Keys::Format, attrs.malformed, NullPolicy::AllowNullAsAbsent);
  }
  // Fall back to the deprecated `output_format` field when `output_config.format` is absent.
  if (format == nullptr) {
    format = readObject(json, Keys::OutputFormat, attrs.malformed, NullPolicy::AllowNullAsAbsent);
  }
  if (format != nullptr) {
    attrs.output_type = std::string(readFormatObjectType(*format, attrs.malformed));
  }
}

// `.../models/{model}:generateContent` or `:streamGenerateContent`, which Vertex nests too.
void readGeminiTarget(absl::string_view path, RequestAttributes& attrs) {
  path = path.substr(0, path.find('?'));
  const size_t last_slash = path.rfind('/');
  if (last_slash == absl::string_view::npos ||
      !absl::EndsWith(path.substr(0, last_slash), "/models")) {
    return;
  }
  const absl::string_view segment = path.substr(last_slash + 1);
  const size_t colon = segment.find(':');
  if (colon == absl::string_view::npos) {
    return;
  }
  const absl::string_view model = segment.substr(0, colon);
  const absl::string_view operation = segment.substr(colon + 1);
  if (model.empty()) {
    return;
  }
  if (operation == "generateContent") {
    attrs.stream = false;
  } else if (operation == "streamGenerateContent") {
    attrs.stream = true;
  } else {
    return;
  }
  if (model.size() > MaxStringValueSize) {
    attrs.malformed = true;
    return;
  }
  attrs.model = std::string(model);
}

void readGeminiGenerateContent(const nlohmann::json& json, absl::string_view path,
                               RequestAttributes& attrs) {
  readGeminiTarget(path, attrs);
  // Gemini's proto3 JSON accepts snake_case field names alongside camelCase.
  const nlohmann::json* config =
      readObject(json, Keys::GenerationConfig, attrs.malformed, NullPolicy::AllowNullAsAbsent);
  if (config == nullptr) {
    config = readObject(json, Keys::GenerationConfigSnake, attrs.malformed,
                        NullPolicy::AllowNullAsAbsent);
  }
  if (config != nullptr) {
    attrs.max_output_tokens =
        readLimitNumberOrString(*config, Keys::MaxOutputTokensCamel, attrs.malformed);
    if (!attrs.max_output_tokens.has_value()) {
      attrs.max_output_tokens =
          readLimitNumberOrString(*config, Keys::MaxOutputTokens, attrs.malformed);
    }

    std::optional<ModalitySignals> modalities =
        readModalitiesArray(*config, Keys::ResponseModalities,
                            ModalityElementPolicy::StringOrProtoEnum, attrs.malformed);
    if (!modalities.has_value()) {
      modalities = readModalitiesArray(*config, Keys::ResponseModalitiesSnake,
                                       ModalityElementPolicy::StringOrProtoEnum, attrs.malformed);
    }

    std::optional<std::string> mime_type =
        readString(*config, Keys::ResponseMimeType, attrs.malformed);
    if (!mime_type.has_value()) {
      mime_type = readString(*config, Keys::ResponseMimeTypeSnake, attrs.malformed);
    }
    const absl::string_view mime_output_type = mime_type.has_value() ? mapMimeType(*mime_type) : "";
    attrs.output_type = std::string(
        combineModalitiesAndFormat(modalities.value_or(ModalitySignals{}), mime_output_type));
  }
  attrs.message_count = readArrayLength(json, Keys::Contents, attrs.malformed);
  attrs.tool_count = readArrayLength(json, Keys::Tools, attrs.malformed);
}

} // namespace

RequestAttributes extractRequestAttributes(LLMProtocol protocol, const nlohmann::json& json,
                                           absl::string_view path) {
  RequestAttributes attrs;
  attrs.llm_protocol = protocol;
  switch (protocol) {
  case LLMProtocol::OpenAiChatCompletions:
    readOpenAiChatCompletions(json, attrs);
    break;
  case LLMProtocol::OpenAiResponses:
    readOpenAiResponses(json, attrs);
    break;
  case LLMProtocol::AnthropicMessages:
    readAnthropicMessages(json, attrs);
    break;
  case LLMProtocol::GeminiGenerateContent:
    readGeminiGenerateContent(json, path, attrs);
    break;
  case LLMProtocol::Unspecified:
    readCommon(json, attrs);
    break;
  }
  return attrs;
}

} // namespace RequestInfo
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
