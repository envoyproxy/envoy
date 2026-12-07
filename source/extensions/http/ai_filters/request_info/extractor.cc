#include "source/extensions/http/ai_filters/request_info/extractor.h"

#include <cmath>
#include <cstdint>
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

// Normalizes a Gemini `responseMimeType` (stripping optional `;...` parameters).
absl::string_view mapMimeType(absl::string_view mime_type) {
  const size_t semicolon = mime_type.find(';');
  if (semicolon != absl::string_view::npos) {
    mime_type = mime_type.substr(0, semicolon);
  }
  mime_type = absl::StripAsciiWhitespace(mime_type);
  if (absl::EqualsIgnoreCase(mime_type, "application/json") ||
      absl::EndsWithIgnoreCase(mime_type, "+json")) {
    return OutputTypeJson;
  }
  if (absl::StartsWithIgnoreCase(mime_type, "image/")) {
    return OutputTypeImage;
  }
  if (absl::StartsWithIgnoreCase(mime_type, "audio/")) {
    return OutputTypeSpeech;
  }
  if (absl::StartsWithIgnoreCase(mime_type, "text/")) {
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

ModalitySignals readOpenAiModalities(const nlohmann::json& json, bool& malformed) {
  ModalitySignals signals;
  const auto it = json.find(Keys::Modalities);
  if (it == json.end() || it->is_null()) {
    return signals;
  }
  if (!it->is_array()) {
    malformed = true;
    return signals;
  }
  for (const nlohmann::json& entry : *it) {
    if (!entry.is_string()) {
      malformed = true;
      continue;
    }
    const auto& modality = entry.get_ref<const std::string&>();
    if (modality.size() > MaxStringValueSize) {
      malformed = true;
      continue;
    }
    if (absl::EqualsIgnoreCase(modality, "image")) {
      signals.has_image = true;
    } else if (absl::EqualsIgnoreCase(modality, "audio") ||
               absl::EqualsIgnoreCase(modality, "speech")) {
      signals.has_speech = true;
    } else if (absl::EqualsIgnoreCase(modality, "text")) {
      signals.has_text = true;
    }
  }
  return signals;
}

// Reads a non-negative integral JSON number for a Proto3 enum array element.
std::optional<uint64_t> readNonNegativeIntegralNumber(const nlohmann::json& value,
                                                      bool& malformed) {
  if (value.is_number_integer()) {
    if (value.is_number_unsigned()) {
      const uint64_t num = value.get<uint64_t>();
      if (num > MaxSafeCount) {
        malformed = true;
        return std::nullopt;
      }
      return num;
    }
    const int64_t num = value.get<int64_t>();
    if (num < 0 || static_cast<uint64_t>(num) > MaxSafeCount) {
      malformed = true;
      return std::nullopt;
    }
    return static_cast<uint64_t>(num);
  }
  if (value.is_number_float()) {
    const double as_double = value.get<double>();
    if (!std::isfinite(as_double) || as_double < 0 ||
        as_double > static_cast<double>(MaxSafeCount) || std::trunc(as_double) != as_double) {
      malformed = true;
      return std::nullopt;
    }
    return static_cast<uint64_t>(as_double);
  }
  malformed = true;
  return std::nullopt;
}

// Reads a Gemini `responseModalities` / `response_modalities` array. Returns std::nullopt when
// the key is absent, null, or not an array so the caller can fall back to the snake_case alias.
std::optional<ModalitySignals> readGeminiModalitiesArray(const nlohmann::json& config,
                                                         absl::string_view key, bool& malformed) {
  const auto it = config.find(key);
  if (it == config.end() || it->is_null()) {
    return std::nullopt;
  }
  if (!it->is_array()) {
    malformed = true;
    return std::nullopt;
  }
  ModalitySignals signals;
  for (const nlohmann::json& entry : *it) {
    if (entry.is_string()) {
      const auto& modality = entry.get_ref<const std::string&>();
      if (modality.size() > MaxStringValueSize) {
        malformed = true;
        continue;
      }
      if (absl::EqualsIgnoreCase(modality, "image")) {
        signals.has_image = true;
      } else if (absl::EqualsIgnoreCase(modality, "audio")) {
        signals.has_speech = true;
      } else if (absl::EqualsIgnoreCase(modality, "text")) {
        signals.has_text = true;
      }
      continue;
    }
    // Gemini Modality proto enum values: TEXT = 1, IMAGE = 2, AUDIO = 3.
    const std::optional<uint64_t> enum_num = readNonNegativeIntegralNumber(entry, malformed);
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

  const ModalitySignals modalities = readOpenAiModalities(json, attrs.malformed);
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

  absl::string_view output_type;
  if (const nlohmann::json* output_config =
          readObject(json, Keys::OutputConfig, attrs.malformed, NullPolicy::AllowNullAsAbsent);
      output_config != nullptr) {
    if (const nlohmann::json* format = readObject(*output_config, Keys::Format, attrs.malformed,
                                                  NullPolicy::AllowNullAsAbsent);
        format != nullptr) {
      output_type = readFormatObjectType(*format, attrs.malformed);
    }
  }
  // Fall back to the deprecated `output_format` field when `output_config.format` is absent.
  if (output_type.empty()) {
    if (const nlohmann::json* output_format =
            readObject(json, Keys::OutputFormat, attrs.malformed, NullPolicy::AllowNullAsAbsent);
        output_format != nullptr) {
      output_type = readFormatObjectType(*output_format, attrs.malformed);
    }
  }
  attrs.output_type = std::string(output_type);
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
        readGeminiModalitiesArray(*config, Keys::ResponseModalities, attrs.malformed);
    if (!modalities.has_value()) {
      modalities =
          readGeminiModalitiesArray(*config, Keys::ResponseModalitiesSnake, attrs.malformed);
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
