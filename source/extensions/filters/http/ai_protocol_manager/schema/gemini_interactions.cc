#include "source/extensions/filters/http/ai_protocol_manager/schema/gemini_interactions.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace GeminiInteractions {

// Unlike generateContent, fields are snake case only, so properties declare no aliases. Optional
// fields are nullable, and conversation content and opaque tokens are offloadable.

namespace {

Schema contentSchema() {
  return Schema::object({
      {"type", Schema::string().required()},
      {"text", Schema::string().offloadable().nullable()},
      {"data", Schema::string().offloadable().nullable()},
      {"uri", Schema::string().offloadable().nullable()},
      {"mime_type", Schema::string().nullable()},
  });
}

// Content blocks, steps and turns in one flat object; which fields go together is left to the API.
Schema turnSchema() {
  Schema schema = Schema::object({
      {"type", Schema::string().nullable()},
      {"role", Schema::string().nullable()},
      {"text", Schema::string().offloadable().nullable()},
      {"data", Schema::string().offloadable().nullable()},
      {"uri", Schema::string().offloadable().nullable()},
      {"mime_type", Schema::string().nullable()},
      {"content",
       Schema::oneOf({Schema::string().offloadable(), Schema::array(contentSchema())}).nullable()},
      {"id", Schema::string().nullable()},
      {"call_id", Schema::string().nullable()},
      {"name", Schema::string().nullable()},
      {"arguments", Schema::object({}).nullable()},
      // Unchecked: the reference (string or content blocks) and developer guide (object) disagree.
      {"result", Schema::any()},
      {"is_error", Schema::boolean().nullable()},
      // Opaque, with no documented size bound.
      {"signature", Schema::string().offloadable().nullable()},
  });
  schema.atLeastOneOf({"type", "role"});
  return schema;
}

Schema toolSchema() {
  return Schema::object({
      {"type", Schema::string().required()},
      {"name", Schema::string().nullable()},
      {"description", Schema::string().offloadable().nullable()},
      {"parameters", Schema::object({}).nullable()},
  });
}

} // namespace

PayloadSchema createPayloadSchema() {
  return PayloadSchema{
      /*request_schema=*/RequestSchema{
          Schema::object({
                             // Kept inline, for the AI filters after this one.
                             {"model", Schema::string().nullable()},
                             {"agent", Schema::string().nullable()},
                             {"input", Schema::oneOf({
                                                         Schema::string().offloadable(),
                                                         turnSchema(),
                                                         Schema::array(turnSchema()),
                                                     })
                                           .nullable()},
                             {"system_instruction", Schema::string().offloadable().nullable()},
                             {"tools", Schema::array(toolSchema()).nullable()},
                             // Objects only: the API takes looser values, e.g. numeric strings.
                             {"generation_config", Schema::object({}).nullable()},
                             {"agent_config", Schema::object({}).nullable()},
                             {"response_format",
                              Schema::oneOf({Schema::object({}), Schema::array(Schema::object({}))})
                                  .nullable()},
                             {"stream", Schema::boolean().nullable()},
                             {"store", Schema::boolean().nullable()},
                             {"background", Schema::boolean().nullable()},
                             {"previous_interaction_id", Schema::string().nullable()},
                             // Opaque, with no documented size bound.
                             {"continuation_token", Schema::string().offloadable().nullable()},
                         })
              .atLeastOneOf({"model", "agent"})
              .atMostOneOf({"model", "agent"})
              .atMostOneOf({"generation_config", "agent_config"})
              // Rejecting unknown fields would fail every field the API adds later.
              .allowUnknownFields(true),
          /*streamable_field_order=*/
          {
              "input",
              "input.text",
              "input.data",
              "input.uri",
              "input.content",
              "input.content[].text",
              "input.content[].data",
              "input.content[].uri",
              "input.signature",
              "input[].text",
              "input[].data",
              "input[].uri",
              "input[].content",
              "input[].content[].text",
              "input[].content[].data",
              "input[].content[].uri",
              "input[].signature",
              "system_instruction",
              "tools[].description",
              "continuation_token",
          }},
      /*response_schema=*/ResponseSchema{}};
}

} // namespace GeminiInteractions
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
