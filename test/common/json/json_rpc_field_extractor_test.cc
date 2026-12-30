#include "source/common/json/json_rpc_field_extractor.h"

#include "test/test_common/struct_matchers.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::DoubleNear;
using testing::ElementsAre;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Json {
namespace {

class ExtractorTestJsonRpcParserConfig : public JsonRpcParserConfig {
public:
  ExtractorTestJsonRpcParserConfig() { initializeDefaultsImpl(); }

protected:
  void initializeDefaults() override { initializeDefaultsImpl(); }
  void initializeDefaultsImpl() {
    always_extract_.insert("id");
    always_extract_.insert("jsonrpc");
    always_extract_.insert("method");
    addMethodConfig("method1", {AttributeExtractionRule("params.param1"),
                                AttributeExtractionRule("params.param2")});
    addMethodConfig("method2", {AttributeExtractionRule("params.nested.param3")});
    addMethodConfig(
        "method_types",
        {AttributeExtractionRule("params.bool"), AttributeExtractionRule("params.uint32"),
         AttributeExtractionRule("params.double"), AttributeExtractionRule("params.float"),
         AttributeExtractionRule("params.null"), AttributeExtractionRule("params.byte")});
  }
};

class TestJsonRpcFieldExtractor : public JsonRpcFieldExtractor {
public:
  TestJsonRpcFieldExtractor(Protobuf::Struct& metadata, const JsonRpcParserConfig& config)
      : JsonRpcFieldExtractor(metadata, config) {}

  bool list_supported = false;

protected:
  absl::string_view protocolName() const override { return "TestProtocol"; }
  absl::string_view jsonRpcVersion() const override { return "2.0"; }
  absl::string_view jsonRpcField() const override { return "jsonrpc"; }
  absl::string_view methodField() const override { return "method"; }
  bool lists_supported() const override { return list_supported; }

public:
  size_t missingRequiredFieldCount() const { return missing_required_fields_.size(); }
};

class JsonRpcFieldExtractorTest : public testing::Test {};

TEST_F(JsonRpcFieldExtractorTest, ExtractFields) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.StartObject("params");
  extractor.RenderString("param1", "value1");
  extractor.RenderInt32("param2", 123);
  extractor.EndObject();
  extractor.RenderInt32("id", 1);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method1", extractor.getMethod());

  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(
                  IsStructString("jsonrpc", "2.0"), IsStructString("method", "method1"),
                  IsStructNumber("id", 1),
                  IsStructStruct("params", UnorderedElementsAre(IsStructString("param1", "value1"),
                                                                IsStructNumber("param2", 123)))));
}

TEST_F(JsonRpcFieldExtractorTest, NestedField) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method2");
  extractor.StartObject("params");
  extractor.StartObject("nested");
  extractor.RenderString("param3", "value3");
  extractor.EndObject();
  extractor.EndObject();
  extractor.RenderInt32("id", 2);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method2", extractor.getMethod());

  EXPECT_THAT(
      metadata.fields(),
      UnorderedElementsAre(
          IsStructString("jsonrpc", "2.0"), IsStructString("method", "method2"),
          IsStructNumber("id", 2),
          IsStructStruct(
              "params", UnorderedElementsAre(IsStructStruct(
                            "nested", UnorderedElementsAre(IsStructString("param3", "value3")))))));
}

TEST_F(JsonRpcFieldExtractorTest, ListFieldSupported) {
  ExtractorTestJsonRpcParserConfig config;
  config.addMethodConfig("method_list", {AttributeExtractionRule("params.list")});
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);
  extractor.list_supported = true;

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method_list");
  extractor.StartObject("params");
  extractor.StartList("list");
  extractor.RenderString("", "value0");
  extractor.RenderString("", "value1");
  extractor.EndList();
  extractor.EndObject();
  extractor.RenderInt32("id", 3);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method_list", extractor.getMethod());

  EXPECT_THAT(
      metadata.fields(),
      UnorderedElementsAre(
          IsStructString("jsonrpc", "2.0"), IsStructString("method", "method_list"),
          IsStructNumber("id", 3),
          IsStructStruct("params", UnorderedElementsAre(IsStructList(
                                       "list", ElementsAre(IsStructValueString("value0"),
                                                           IsStructValueString("value1")))))));
}

TEST_F(JsonRpcFieldExtractorTest, NestedListField) {
  ExtractorTestJsonRpcParserConfig config;
  config.addMethodConfig("method_list", {AttributeExtractionRule("params.list")});
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);
  extractor.list_supported = true;

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method_list");
  extractor.StartObject("params");
  extractor.StartList("list");
  extractor.RenderString("", "value0");
  // nested list
  extractor.StartList("");
  extractor.RenderString("", "nested_value0");
  extractor.RenderString("", "nested_value1");
  extractor.EndList();
  extractor.RenderString("", "value1");
  extractor.EndList();
  extractor.EndObject();
  extractor.RenderInt32("id", 5);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method_list", extractor.getMethod());

  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(
                  IsStructString("jsonrpc", "2.0"), IsStructString("method", "method_list"),
                  IsStructNumber("id", 5),
                  IsStructStruct("params",
                                 UnorderedElementsAre(IsStructList(
                                     "list", ElementsAre(IsStructValueString("value0"),
                                                         IsStructValueList(ElementsAre(
                                                             IsStructValueString("nested_value0"),
                                                             IsStructValueString("nested_value1"))),
                                                         IsStructValueString("value1")))))));
}

TEST_F(JsonRpcFieldExtractorTest, AllTypes) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method_types");
  extractor.StartObject("params");
  extractor.RenderBool("bool", true);
  extractor.RenderUint32("uint32", 4294967295);
  extractor.RenderDouble("double", 123.456);
  extractor.RenderFloat("float", 789.101f);
  extractor.RenderNull("null");
  extractor.RenderBytes("byte", "byte_value");
  extractor.EndObject();
  extractor.RenderInt32("id", 4);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method_types", extractor.getMethod());

  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(
                  IsStructString("jsonrpc", "2.0"), IsStructString("method", "method_types"),
                  IsStructNumber("id", 4),
                  IsStructStruct("params", UnorderedElementsAre(
                                               IsStructBool("bool", true),
                                               IsStructNumber("uint32", 4294967295),
                                               IsStructNumber("double", 123.456),
                                               IsStructNumber("float", DoubleNear(789.101, 0.001)),
                                               IsStructNull("null", Protobuf::NULL_VALUE),
                                               IsStructString("byte", "byte_value")))));
}

TEST_F(JsonRpcFieldExtractorTest, NoListSupport) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method_list");
  extractor.StartObject("params");
  extractor.StartList("list");
  extractor.RenderString("", "value0");
  extractor.RenderBool("ignored_bool", true);
  extractor.RenderInt64("ignored_int64", 123);
  extractor.RenderUint64("ignored_uint64", 456);
  extractor.RenderDouble("ignored_double", 1.23);
  extractor.RenderNull("ignored_null");
  // This object should be ignored
  extractor.StartObject("");
  extractor.RenderString("a", "b");
  extractor.EndObject();
  extractor.RenderString("", "value1");
  extractor.EndList();
  extractor.EndObject();
  extractor.RenderInt32("id", 3);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method_list", extractor.getMethod());

  EXPECT_THAT(metadata.fields(), UnorderedElementsAre(IsStructString("jsonrpc", "2.0"),
                                                      IsStructString("method", "method_list"),
                                                      IsStructNumber("id", 3)));
}

TEST_F(JsonRpcFieldExtractorTest, IgnoresEventsAfterRootObjectCloses) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);
  extractor.list_supported = true;

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.StartObject("params");
  extractor.RenderString("param1", "value1");
  extractor.EndObject();
  extractor.RenderInt32("id", 6);
  // Every field for the method is collected, but the root object is still open.
  EXPECT_FALSE(extractor.isParsingComplete());
  extractor.EndObject();
  EXPECT_TRUE(extractor.isParsingComplete());

  // Nothing after the root object changes the result.
  extractor.StartObject("ignored_object");
  extractor.EndObject();
  extractor.StartList("ignored_list");
  extractor.EndList();
  extractor.RenderString("method", "method2");
  extractor.RenderBool("ignored_bool", true);
  extractor.RenderInt64("ignored_int64", 123);
  extractor.RenderUint64("ignored_uint64", 456);
  extractor.RenderDouble("ignored_double", 1.23);
  extractor.RenderNull("ignored_null");

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method1", extractor.getMethod());
  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(IsStructString("jsonrpc", "2.0"),
                                   IsStructString("method", "method1"), IsStructNumber("id", 6),
                                   IsStructStruct("params", UnorderedElementsAre(IsStructString(
                                                                "param1", "value1")))));
}

TEST_F(JsonRpcFieldExtractorTest, RepeatedKeysLastOccurrenceWins) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method2");
  extractor.StartObject("params");
  extractor.RenderString("param1", "first");
  extractor.RenderString("param2", "first");
  extractor.EndObject();
  extractor.RenderInt32("id", 6);
  extractor.RenderString("method", "method1");
  // The repeated object replaces the earlier one instead of merging into it.
  extractor.StartObject("params");
  extractor.RenderString("param1", "second");
  extractor.EndObject();
  extractor.EndObject();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method1", extractor.getMethod());
  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(IsStructString("jsonrpc", "2.0"),
                                   IsStructString("method", "method1"), IsStructNumber("id", 6),
                                   IsStructStruct("params", UnorderedElementsAre(IsStructString(
                                                                "param1", "second")))));
}

TEST_F(JsonRpcFieldExtractorTest, RepeatedListReplacesEarlierList) {
  ExtractorTestJsonRpcParserConfig config;
  config.addMethodConfig("method_list", {AttributeExtractionRule("params.list")});
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);
  extractor.list_supported = true;

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method_list");
  extractor.StartObject("params");
  extractor.StartList("list");
  extractor.RenderString("", "first0");
  extractor.RenderString("", "first1");
  extractor.EndList();
  extractor.StartList("list");
  extractor.RenderString("", "second0");
  extractor.EndList();
  extractor.EndObject();
  extractor.RenderInt32("id", 7);
  extractor.EndObject();

  EXPECT_THAT(
      metadata.fields(),
      UnorderedElementsAre(
          IsStructString("jsonrpc", "2.0"), IsStructString("method", "method_list"),
          IsStructNumber("id", 7),
          IsStructStruct("params", UnorderedElementsAre(IsStructList(
                                       "list", ElementsAre(IsStructValueString("second0")))))));
}

TEST_F(JsonRpcFieldExtractorTest, LaterInvalidJsonRpcVersionMakesRequestInvalid) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.RenderInt32("id", 1);
  extractor.RenderString("jsonrpc", "1.0");
  extractor.EndObject();

  EXPECT_FALSE(extractor.isValidJsonRpc());
  EXPECT_TRUE(metadata.fields().empty());
}

TEST_F(JsonRpcFieldExtractorTest, LaterValidJsonRpcVersionMakesRequestValid) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "1.0");
  extractor.RenderString("method", "method1");
  extractor.RenderInt32("id", 1);
  extractor.RenderString("jsonrpc", "2.0");
  extractor.EndObject();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method1", extractor.getMethod());
}

TEST_F(JsonRpcFieldExtractorTest, LaterNonStringMethodMakesRequestInvalid) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.RenderInt32("id", 1);
  extractor.RenderInt32("method", 5);
  extractor.EndObject();

  EXPECT_FALSE(extractor.isValidJsonRpc());
  EXPECT_EQ("", extractor.getMethod());
  EXPECT_TRUE(metadata.fields().empty());
}

TEST_F(JsonRpcFieldExtractorTest, LaterStringMethodReplacesNonStringMethod) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.StartObject("method");
  extractor.RenderString("name", "method2");
  extractor.EndObject();
  extractor.RenderInt32("id", 1);
  extractor.RenderString("method", "method1");
  extractor.EndObject();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_EQ("method1", extractor.getMethod());
  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(IsStructString("jsonrpc", "2.0"),
                                   IsStructString("method", "method1"), IsStructNumber("id", 1)));
}

TEST_F(JsonRpcFieldExtractorTest, EmptyKeyObjectKeepsParentObject) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.StartObject("params");
  // An object with an empty key must not end the enclosing "params" object.
  extractor.StartObject("");
  extractor.EndObject();
  extractor.RenderString("param1", "value1");
  extractor.RenderString("method", "method2");
  extractor.EndObject();
  extractor.RenderInt32("id", 1);
  extractor.EndObject();

  EXPECT_EQ("method1", extractor.getMethod());
  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(IsStructString("jsonrpc", "2.0"),
                                   IsStructString("method", "method1"), IsStructNumber("id", 1),
                                   IsStructStruct("params", UnorderedElementsAre(IsStructString(
                                                                "param1", "value1")))));
}

// An empty key inside an object is a key like any other, so a later value under it replaces an
// earlier object or list (last key wins), as a last-key-wins upstream reads it.
TEST_F(JsonRpcFieldExtractorTest, EmptyKeyValueReplacesEarlierContainer) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);
  extractor.list_supported = true;

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.StartObject("params");
  extractor.StartObject("param1");
  extractor.StartObject("");
  extractor.RenderString("role", "admin");
  extractor.EndObject();
  extractor.RenderNull("");
  extractor.EndObject();
  extractor.StartObject("param2");
  extractor.StartList("");
  extractor.RenderString("", "admin");
  extractor.EndList();
  extractor.RenderString("", "user");
  extractor.EndObject();
  extractor.EndObject();
  extractor.RenderInt32("id", 1);
  extractor.EndObject();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_THAT(
      metadata.fields(),
      UnorderedElementsAre(
          IsStructString("jsonrpc", "2.0"), IsStructString("method", "method1"),
          IsStructNumber("id", 1),
          IsStructStruct(
              "params",
              UnorderedElementsAre(
                  IsStructStruct("param1",
                                 UnorderedElementsAre(IsStructNull("", Protobuf::NULL_VALUE))),
                  IsStructStruct("param2", UnorderedElementsAre(IsStructString("", "user")))))));
}

TEST_F(JsonRpcFieldExtractorTest, DottedKeyIsNotANestedPath) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.StartObject("params");
  extractor.RenderString("param1", "value1");
  // Keys that contain a "." are distinct keys, not the paths "params.param1" or "id".
  extractor.RenderString("x.param1", "other");
  extractor.EndObject();
  extractor.RenderInt32("id", 1);
  extractor.RenderString("params.param1", "other");
  extractor.RenderString("x.id", "other");
  extractor.EndObject();

  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(IsStructString("jsonrpc", "2.0"),
                                   IsStructString("method", "method1"), IsStructNumber("id", 1),
                                   IsStructStruct("params", UnorderedElementsAre(IsStructString(
                                                                "param1", "value1")))));
}

TEST_F(JsonRpcFieldExtractorTest, InvalidJsonRpcMissingVersion) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("method", "method1");
  extractor.RenderInt32("id", 1);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_FALSE(extractor.isValidJsonRpc());
}

TEST_F(JsonRpcFieldExtractorTest, InvalidJsonRpcMissingMethod) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderInt32("id", 1);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_FALSE(extractor.isValidJsonRpc());
}

TEST_F(JsonRpcFieldExtractorTest, ResponseWithResult) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("result", "success");
  extractor.RenderInt32("id", 1);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(IsStructString("result", "success"), IsStructNumber("id", 1),
                                   IsStructString("jsonrpc", "2.0")));
}

TEST_F(JsonRpcFieldExtractorTest, ResponseWithError) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.StartObject("error");
  extractor.RenderInt32("code", -32602);
  extractor.RenderString("message", "Invalid parameters");
  extractor.EndObject();
  extractor.RenderInt32("id", 1);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_TRUE(extractor.isValidJsonRpc());
  EXPECT_THAT(metadata.fields(),
              UnorderedElementsAre(
                  IsStructStruct("error", UnorderedElementsAre(
                                              IsStructNumber("code", -32602),
                                              IsStructString("message", "Invalid parameters"))),
                  IsStructNumber("id", 1), IsStructString("jsonrpc", "2.0")));
}

TEST_F(JsonRpcFieldExtractorTest, InvalidJsonRpcResponseMissingResultAndError) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderInt32("id", 1);
  extractor.EndObject();
  extractor.finalizeExtraction();

  EXPECT_FALSE(extractor.isValidJsonRpc());
}

// A root that is a list, such as a batch, is not a single request. An object inside it is not taken
// for the root, so a valid first element does not make the message valid.
TEST_F(JsonRpcFieldExtractorTest, RootListIsNotValid) {
  for (const bool list_supported : {true, false}) {
    ExtractorTestJsonRpcParserConfig config;
    Protobuf::Struct metadata;
    TestJsonRpcFieldExtractor extractor(metadata, config);
    extractor.list_supported = list_supported;

    extractor.StartList("");
    extractor.StartObject("");
    extractor.RenderString("jsonrpc", "2.0");
    extractor.RenderString("method", "method1");
    extractor.RenderInt32("id", 1);
    extractor.EndObject();
    EXPECT_FALSE(extractor.isParsingComplete());
    extractor.StartObject("");
    extractor.RenderString("jsonrpc", "2.0");
    extractor.RenderString("method", "method2");
    extractor.EndObject();
    extractor.EndList();

    EXPECT_TRUE(extractor.isParsingComplete());
    EXPECT_FALSE(extractor.isValidJsonRpc());
    EXPECT_TRUE(metadata.fields().empty());

    // Finishing the parse does not change the result.
    extractor.finalizeExtraction();
    EXPECT_FALSE(extractor.isValidJsonRpc());
    EXPECT_TRUE(metadata.fields().empty());
  }
}

// finalizeExtraction runs when the root closes and again when the parse finishes. The fields are
// copied, and the missing required fields recorded, only once.
TEST_F(JsonRpcFieldExtractorTest, FinalizeExtractionRunsOnce) {
  ExtractorTestJsonRpcParserConfig config;
  Protobuf::Struct metadata;
  TestJsonRpcFieldExtractor extractor(metadata, config);

  extractor.StartObject("");
  extractor.RenderString("jsonrpc", "2.0");
  extractor.RenderString("method", "method1");
  extractor.StartObject("params");
  extractor.RenderString("param1", "value1");
  extractor.EndObject();
  extractor.EndObject();

  EXPECT_TRUE(extractor.isParsingComplete());
  EXPECT_EQ(1u, extractor.missingRequiredFieldCount());
  const std::string before = metadata.DebugString();

  extractor.finalizeExtraction();
  EXPECT_EQ(1u, extractor.missingRequiredFieldCount());
  EXPECT_EQ(before, metadata.DebugString());
}

} // namespace
} // namespace Json
} // namespace Envoy
