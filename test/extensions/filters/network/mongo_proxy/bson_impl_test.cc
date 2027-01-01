#include <string>

#include "source/common/buffer/buffer_impl.h"
#include "source/extensions/filters/network/mongo_proxy/bson_impl.h"

#include "test/test_common/printers.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace MongoProxy {
namespace Bson {

TEST(BsonImplTest, BadCast) {
  DocumentSharedPtr doc = DocumentImpl::create()->addString("hello", "world");
  EXPECT_THROW(doc->values().front()->asDouble(), EnvoyException);
}

TEST(BsonImplTest, Equal) {
  DocumentSharedPtr doc1 = DocumentImpl::create();
  DocumentSharedPtr doc2 = DocumentImpl::create()->addString("hello", "world");
  EXPECT_FALSE(*doc1 == *doc2);

  doc1->addDouble("hello", 2.0);
  EXPECT_FALSE(*doc1 == *doc2);
}

TEST(BsonImplTest, InvalidMessageLength) {
  Buffer::OwnedImpl buffer;
  BufferHelper::writeInt32(buffer, 100);
  EXPECT_THROW(DocumentImpl::create(buffer, 100), EnvoyException);
}

TEST(BsonImplTest, InvalidElementType) {
  Buffer::OwnedImpl buffer;
  std::string key_name("hello");
  BufferHelper::writeInt32(buffer, 4 + 1 + key_name.size() + 1);
  uint8_t invalid_element_type = 0x20;
  buffer.add(&invalid_element_type, sizeof(invalid_element_type));
  BufferHelper::writeCString(buffer, key_name);
  EXPECT_THROW(DocumentImpl::create(buffer, 100), EnvoyException);
}

TEST(BsonImplTest, InvalodDocumentTermination) {
  Buffer::OwnedImpl buffer;
  BufferHelper::writeInt32(buffer, 5);
  uint8_t invalid_document_end = 0x1;
  buffer.add(&invalid_document_end, sizeof(invalid_document_end));
  EXPECT_THROW(DocumentImpl::create(buffer, 100), EnvoyException);
}

TEST(BsonImplTest, DocumentSizeUnderflow) {
  Buffer::OwnedImpl buffer;
  BufferHelper::writeInt32(buffer, 2);
  EXPECT_THROW(DocumentImpl::create(buffer, 100), EnvoyException);
}

TEST(BufferHelperTest, InvalidSize) {
  {
    Buffer::OwnedImpl buffer;
    EXPECT_THROW(BufferHelper::peekInt32(buffer), EnvoyException);
    EXPECT_THROW(BufferHelper::removeByte(buffer), EnvoyException);
    EXPECT_THROW(BufferHelper::removeBytes(buffer, nullptr, 1), EnvoyException);
    EXPECT_THROW(BufferHelper::removeCString(buffer), EnvoyException);
    EXPECT_THROW(BufferHelper::removeDouble(buffer), EnvoyException);
    EXPECT_THROW(BufferHelper::removeInt64(buffer), EnvoyException);
    EXPECT_THROW(BufferHelper::removeString(buffer), EnvoyException);
  }

  {
    Buffer::OwnedImpl buffer;
    BufferHelper::writeInt32(buffer, 4);
    EXPECT_THROW(BufferHelper::removeString(buffer), EnvoyException);
  }

  {
    Buffer::OwnedImpl buffer;
    BufferHelper::writeInt32(buffer, 4);
    uint8_t dummy = 0;
    buffer.add(&dummy, sizeof(dummy));
    EXPECT_THROW(BufferHelper::removeBinary(buffer), EnvoyException);
  }
}

TEST(BsonImplTest, StringContainsNullBytes) {
  std::string s("hello\0world", 11);
  Buffer::OwnedImpl buffer;
  BufferHelper::writeString(buffer, s);
  EXPECT_TRUE(BufferHelper::removeString(buffer) == s);
}

TEST(BsonImplTest, StringSizeObserved) {
  char s[] = "helloworld";
  Buffer::OwnedImpl buffer;

  std::string hello("hello");
  BufferHelper::writeInt32(buffer, hello.size() + 1);
  buffer.add(s, sizeof(s));
  EXPECT_TRUE(BufferHelper::removeString(buffer) == hello);
}

TEST(BsonImplTest, DeeplyNestedDestruction) {
  DocumentSharedPtr root = DocumentImpl::create();
  DocumentSharedPtr current = root;
  for (int i = 0; i < 1000; i++) {
    DocumentSharedPtr next = DocumentImpl::create();
    current->addDocument("a", next);
    current = next;
  }

  root = nullptr;
}

TEST(BsonImplTest, ParsingDepthLimit) {
  Buffer::OwnedImpl data;
  DocumentSharedPtr root = DocumentImpl::create();
  DocumentSharedPtr current = root;
  for (int i = 0; i < 200; i++) {
    DocumentSharedPtr next = DocumentImpl::create();
    current->addDocument("a", next);
    current = next;
  }

  root->encode(data);

  // Now try to parse it. It should throw because 200 > 100.
  EXPECT_THROW_WITH_MESSAGE(DocumentImpl::create(data, 100), EnvoyException,
                            "BSON recursion limit exceeded");
}

TEST(BsonImplTest, ParsingDepthLimitJustBelow) {
  Buffer::OwnedImpl data;
  DocumentSharedPtr root = DocumentImpl::create();
  DocumentSharedPtr current = root;
  for (int i = 0; i < 100; i++) {
    DocumentSharedPtr next = DocumentImpl::create();
    current->addDocument("a", next);
    current = next;
  }

  root->encode(data);

  // This should be fine (100 <= 100).
  DocumentSharedPtr parsed = DocumentImpl::create(data, 100);
  EXPECT_TRUE(*root == *parsed);
}

TEST(BsonImplTest, ConfigurableParsingDepthLimit) {
  Buffer::OwnedImpl data;
  DocumentSharedPtr root = DocumentImpl::create();
  DocumentSharedPtr current = root;
  for (int i = 0; i < 15; i++) {
    DocumentSharedPtr next = DocumentImpl::create();
    current->addDocument("a", next);
    current = next;
  }

  root->encode(data);

  // Now try to parse it with a small limit. It should throw because 15 > 10.
  EXPECT_THROW_WITH_MESSAGE(DocumentImpl::create(data, 10), EnvoyException,
                            "BSON recursion limit exceeded");
}

// The types whose values are not decoded. The bytes are from the BSON specification.
TEST(BsonImplTest, RawTypes) {
  const std::vector<std::pair<Field::Type, std::string>> test_cases = {
      {Field::Type::Undefined, ""},
      {Field::Type::DbPointer, std::string("\x2\0\0\0a\0", 6) + "123456789012"},
      {Field::Type::JavaScript, std::string("\x2\0\0\0a\0", 6)},
      {Field::Type::JavaScriptWithScope, std::string("\xf\0\0\0\x2\0\0\0a\0\x5\0\0\0\0", 15)},
      {Field::Type::Decimal128, "1234567890123456"},
      {Field::Type::MaxKey, ""},
      {Field::Type::MinKey, ""},
  };

  for (const auto& [type, value] : test_cases) {
    // Every byte of the document, to check that the field after the value is found.
    std::string content =
        absl::StrCat(std::string(1, static_cast<char>(type)), "k", std::string(1, '\0'), value,
                     std::string("\x10i\0\x7\0\0\0\0", 8));
    Buffer::OwnedImpl buffer;
    BufferHelper::writeInt32(buffer, 4 + content.size());
    buffer.add(content);
    const std::string encoded = buffer.toString();

    DocumentSharedPtr doc = DocumentImpl::create(buffer, 100);
    EXPECT_EQ(0, buffer.length());
    ASSERT_EQ(2, doc->values().size());
    EXPECT_EQ(type, doc->values().front()->type());
    EXPECT_EQ(value, doc->values().front()->asRaw());
    EXPECT_THROW(doc->values().front()->asString(), EnvoyException);
    EXPECT_EQ(7, doc->find("i")->asInt32());
    EXPECT_THROW(doc->find("i")->asRaw(), EnvoyException);

    DocumentSharedPtr expected =
        DocumentImpl::create()->addRaw("k", type, std::string(value))->addInt32("i", 7);
    EXPECT_TRUE(*doc == *expected);
    EXPECT_FALSE(*doc == *DocumentImpl::create()->addRaw("k", type, "x")->addInt32("i", 7));
    EXPECT_EQ(encoded.size(), expected->byteSize());
    EXPECT_EQ(expected->toString(), doc->toString());
    Buffer::OwnedImpl output;
    expected->encode(output);
    EXPECT_EQ(encoded, output.toString());
  }

  EXPECT_EQ("{\"k\": \"3132\"}",
            DocumentImpl::create()->addRaw("k", Field::Type::Decimal128, "12")->toString());
}

TEST(BsonImplTest, InvalidRawTypes) {
  const std::vector<std::pair<Field::Type, std::string>> test_cases = {
      {Field::Type::DbPointer, std::string("\x2\0\0\0a\0", 6) + "12345678901"},
      {Field::Type::DbPointer, "\xff\xff\xff\xff"},
      {Field::Type::JavaScript, ""},
      {Field::Type::JavaScript, std::string("\x3\0\0\0a\0", 6)},
      {Field::Type::JavaScript, "\xff\xff\xff\xff"},
      {Field::Type::JavaScriptWithScope, std::string("\x3\0\0\0", 4)},
      {Field::Type::JavaScriptWithScope, std::string("\xf\0\0\0\x2\0\0\0a\0\x5\0\0\0", 14)},
      {Field::Type::Decimal128, "123456789012345"},
  };

  for (const auto& [type, value] : test_cases) {
    const std::string content =
        absl::StrCat(std::string(1, static_cast<char>(type)), "k", std::string(1, '\0'), value);
    Buffer::OwnedImpl buffer;
    BufferHelper::writeInt32(buffer, 4 + content.size());
    buffer.add(content);
    EXPECT_THROW(DocumentImpl::create(buffer, 100), EnvoyException);
  }
}

} // namespace Bson
} // namespace MongoProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
