// Copyright 2019 Google Inc. All Rights Reserved.
// Author: kmensah@google.com (Kwasi Mensah)

#include <string>

#include "absl/strings/substitute.h"
#include "bazel/cc_proto_descriptor_library/file_descriptor_info.h"
#include "bazel/cc_proto_descriptor_library/testdata/test-extension.pb.h"
#include "bazel/cc_proto_descriptor_library/testdata/test-extension_descriptor.pb.h"
#include "bazel/cc_proto_descriptor_library/testdata/test.pb.h"
#include "bazel/cc_proto_descriptor_library/testdata/test1_descriptor.pb.h"
#include "bazel/cc_proto_descriptor_library/testdata/test_descriptor.pb.h"
#include "bazel/cc_proto_descriptor_library/text_format_transcoder.h"
#include "gmock/gmock.h"
#include "google/protobuf/descriptor.h"
#include "google/protobuf/descriptor.pb.h"
#include "google/protobuf/dynamic_message.h"
#include "google/protobuf/text_format.h"
#include "gtest/gtest.h"

// NOLINT(namespace-envoy)
namespace {

using google::protobuf::io::ColumnNumber;

class StringErrorCollector : public google::protobuf::io::ErrorCollector {
public:
  // String error_text is unowned and must remain valid during the use of
  // StringErrorCollector.
  // If one_indexing is set to true, all line and column numbers will be
  // increased by one for cases when provided indices are 0-indexed and
  // 1-indexed error messages are desired.
  // If ignore_warnings is set to true, warnings are discarded.
  explicit StringErrorCollector(std::string& error_text, bool one_indexing = false,
                                bool ignore_warnings = false);

  // google::protobuf::io::ErrorCollector:
  void RecordError(int line, int column, absl::string_view message) override;
  void RecordWarning(int line, int column, absl::string_view message) override;

private:
  std::string& error_text_;
  const int index_offset_;
  const bool ignore_warnings_;
};

StringErrorCollector::StringErrorCollector(std::string& error_text, bool one_indexing,
                                           bool ignore_warnings)
    : error_text_(error_text), index_offset_(one_indexing ? 1 : 0),
      ignore_warnings_(ignore_warnings) {}

void StringErrorCollector::RecordError(int line, ColumnNumber column, absl::string_view message) {
  absl::SubstituteAndAppend(&error_text_, "$0($1): $2\n", line + index_offset_,
                            column + index_offset_, message);
}

void StringErrorCollector::RecordWarning(int line, ColumnNumber column, absl::string_view message) {
  if (ignore_warnings_) {
    return;
  }
  RecordError(line, column, message);
}

// Envoy's top-level .bazelrc strips log messages by setting ABSL_MIN_LOG_LEVEL. The process still
// dies, but without the message, so only check the message when it's compiled in.
#ifdef ABSL_MIN_LOG_LEVEL
#define EXPECT_DEBUG_DEATH_WITH_LOG(statement, message) EXPECT_DEBUG_DEATH(statement, "")
#else
#define EXPECT_DEBUG_DEATH_WITH_LOG(statement, message) EXPECT_DEBUG_DEATH(statement, message)
#endif

using ::testing::Eq;
using ::testing::Test;

TEST(TextFormatTranscoderTest, TextFormatWorks) {
  cc_proto_descriptor_library::TextFormatTranscoder reserializer;
  reserializer.loadFileDescriptors(
      protobuf::reflection::bazel_cc_proto_descriptor_library_testdata_test::kFileDescriptorInfo);

  testdata::dynamic_descriptors::Foo concrete_message;
  ASSERT_TRUE(reserializer.parseInto(R"text(
bar: "hello world"
)text",
                                     &concrete_message));

  ASSERT_THAT(concrete_message.bar(), Eq("hello world"));
}

TEST(TextFormatTranscoderTest, InvalidDescriptorsAreNotRegistered) {
  const auto& original =
      protobuf::reflection::bazel_cc_proto_descriptor_library_testdata_test::kFileDescriptorInfo;
  // A truncated descriptor, and one with a trailing byte that isn't a valid tag.
  const std::string descriptor_bytes(original.file_descriptor_bytes);
  for (const auto& invalid_bytes :
       {descriptor_bytes.substr(0, descriptor_bytes.size() - 1), descriptor_bytes + "\x80"}) {
    cc_proto_descriptor_library::TextFormatTranscoder reserializer(false);
    const cc_proto_descriptor_library::internal::FileDescriptorInfo invalid_descriptor{
        original.file_name, invalid_bytes, original.deps};
    EXPECT_DEBUG_DEATH_WITH_LOG(reserializer.loadFileDescriptors(invalid_descriptor),
                                "Failed to parse embedded file descriptor for: .*test\\.proto");

    testdata::dynamic_descriptors::Foo concrete_message;
    std::string error_text;
    StringErrorCollector error_collector(error_text);
    EXPECT_FALSE(reserializer.parseInto("bar: 'hello world'", &concrete_message, &error_collector));
    EXPECT_EQ(error_text,
              "0(0): Could not find descriptor for: testdata.dynamic_descriptors.Foo\n");

    reserializer.loadFileDescriptors(original);
    ASSERT_TRUE(reserializer.parseInto("bar: 'hello world'", &concrete_message));
    EXPECT_EQ(concrete_message.bar(), "hello world");
  }
}

TEST(TextFormatTranscoderTest, UnbuildableDescriptorsAreNotRegistered) {
  const auto& original =
      protobuf::reflection::bazel_cc_proto_descriptor_library_testdata_test::kFileDescriptorInfo;
  google::protobuf::FileDescriptorProto descriptor;
  testdata::dynamic_descriptors::Foo::descriptor()->file()->CopyTo(&descriptor);
  // Parses, but references a type that does not exist, so it cannot be built.
  auto* field = descriptor.mutable_message_type(0)->mutable_field(0);
  field->set_type(google::protobuf::FieldDescriptorProto::TYPE_MESSAGE);
  field->set_type_name(".testdata.dynamic_descriptors.DoesNotExist");
  std::string descriptor_bytes;
  ASSERT_TRUE(descriptor.SerializeToString(&descriptor_bytes));
  const cc_proto_descriptor_library::internal::FileDescriptorInfo unbuildable_descriptor{
      original.file_name, descriptor_bytes, original.deps};
  cc_proto_descriptor_library::TextFormatTranscoder reserializer(false);
  EXPECT_DEBUG_DEATH_WITH_LOG(reserializer.loadFileDescriptors(unbuildable_descriptor),
                              "Failed to build embedded file descriptor for: .*test\\.proto");

  testdata::dynamic_descriptors::Foo concrete_message;
  std::string error_text;
  StringErrorCollector error_collector(error_text);
  EXPECT_FALSE(reserializer.parseInto("bar: 'hello world'", &concrete_message, &error_collector));
  EXPECT_EQ(error_text, "0(0): Could not find descriptor for: testdata.dynamic_descriptors.Foo\n");

  reserializer.loadFileDescriptors(original);
  ASSERT_TRUE(reserializer.parseInto("bar: 'hello world'", &concrete_message));
  EXPECT_EQ(concrete_message.bar(), "hello world");
}

TEST(TextToBinaryReserializerTest, TextFormatWithExtensionWorks) {
  cc_proto_descriptor_library::TextFormatTranscoder reserializer;
  const auto& file_descriptor_info = protobuf::reflection::
      bazel_cc_proto_descriptor_library_testdata_test_extension::kFileDescriptorInfo;
  reserializer.loadFileDescriptors(file_descriptor_info);

  std::string error_text;
  StringErrorCollector error_collector(error_text);
  testdata::dynamic_descriptors::Foo concrete_message;
  ASSERT_TRUE(reserializer.parseInto(R"text(
bar: "hello world"
[testdata.dynamic_descriptors.number]: 20
)text",
                                     &concrete_message, &error_collector));

  ASSERT_THAT(error_text, Eq(""));

  ASSERT_THAT(concrete_message.bar(), Eq("hello world"));
  ASSERT_THAT(concrete_message.GetExtension(testdata::dynamic_descriptors::number), Eq(20));
}

} // namespace
