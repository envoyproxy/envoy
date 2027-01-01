#include <limits>
#include <optional>

#include "test/test_common/utility.h"

#include "contrib/kafka/filters/network/source/tagged_fields.h"
#include "contrib/kafka/filters/network/test/serialization_utilities.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace Kafka {
namespace SerializationTest {

/**
 * Tests in this file are supposed to check whether serialization operations
 * on Kafka-primitive types (ints, strings, arrays) are behaving correctly.
 */

// Freshly created deserializers should not be ready.
#define TEST_EmptyDeserializerShouldNotBeReady(DeserializerClass)                                  \
  TEST(DeserializerClass, EmptyBufferShouldNotBeReady) {                                           \
    const DeserializerClass testee{};                                                              \
    ASSERT_EQ(testee.ready(), false);                                                              \
  }

TEST_EmptyDeserializerShouldNotBeReady(Int8Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(Int16Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(UInt16Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(Int32Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(UInt32Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(Int64Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(Float64Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(BooleanDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(VarUInt32Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(VarInt32Deserializer);
TEST_EmptyDeserializerShouldNotBeReady(VarInt64Deserializer);

TEST_EmptyDeserializerShouldNotBeReady(StringDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(CompactStringDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(NullableStringDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(NullableCompactStringDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(BytesDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(CompactBytesDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(NullableBytesDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(NullableCompactBytesDeserializer);
using ExampleNullableStructDeserializer = NullableStructDeserializer<Int8Deserializer>;
TEST_EmptyDeserializerShouldNotBeReady(ExampleNullableStructDeserializer);
TEST_EmptyDeserializerShouldNotBeReady(UuidDeserializer);

TEST(ArrayDeserializer, EmptyBufferShouldNotBeReady) {
  // given
  const ArrayDeserializer<Int8Deserializer> testee{};
  // when, then
  ASSERT_EQ(testee.ready(), false);
}

TEST(CompactArrayDeserializer, EmptyBufferShouldNotBeReady) {
  // given
  const CompactArrayDeserializer<Int32Deserializer> testee{};
  // when, then
  ASSERT_EQ(testee.ready(), false);
}

TEST(NullableArrayDeserializer, EmptyBufferShouldNotBeReady) {
  // given
  const NullableArrayDeserializer<Int8Deserializer> testee{};
  // when, then
  ASSERT_EQ(testee.ready(), false);
}

TEST(NullableCompactArrayDeserializer, EmptyBufferShouldNotBeReady) {
  // given
  const NullableCompactArrayDeserializer<Int32Deserializer> testee{};
  // when, then
  ASSERT_EQ(testee.ready(), false);
}

// Extracted test for numeric buffers.
#define TEST_DeserializerShouldDeserialize(BufferClass, DataClass, Value)                          \
  TEST(DataClass, ShouldConsumeCorrectAmountOfData) {                                              \
    /* given */                                                                                    \
    const DataClass value = Value;                                                                 \
    serializeThenDeserializeAndCheckEquality<BufferClass>(value);                                  \
  }

TEST_DeserializerShouldDeserialize(Int8Deserializer, int8_t, 42);
TEST_DeserializerShouldDeserialize(Int16Deserializer, int16_t, 42);
TEST_DeserializerShouldDeserialize(UInt16Deserializer, uint16_t, 42);
TEST_DeserializerShouldDeserialize(Int32Deserializer, int32_t, 42);
TEST_DeserializerShouldDeserialize(UInt32Deserializer, uint32_t, 42);
TEST_DeserializerShouldDeserialize(Int64Deserializer, int64_t, 42);
TEST_DeserializerShouldDeserialize(Float64Deserializer, double, 13.25);
TEST_DeserializerShouldDeserialize(BooleanDeserializer, bool, true);

EncodingContext encoder{-1}; // Provided api_version does not matter for primitive types.

// Variable-length uint32_t tests.

TEST(VarUInt32Deserializer, ShouldDeserialize) {
  const uint32_t value = 0;
  serializeCompactThenDeserializeAndCheckEquality<VarUInt32Deserializer>(value);
}

TEST(VarUInt32Deserializer, ShouldDeserializeMaxUint32) {
  const uint32_t value = std::numeric_limits<uint32_t>::max();
  serializeCompactThenDeserializeAndCheckEquality<VarUInt32Deserializer>(value);
}

TEST(VarUInt32Deserializer, ShouldDeserializeEdgeValues) {
  // Each of these values should fit in 1, 2, 3, 4 bytes.
  std::vector<uint32_t> values = {0x7f, 0x3fff, 0x1fffff, 0xfffffff};
  for (auto i = 0; i < static_cast<int>(values.size()); ++i) {
    // given
    Buffer::OwnedImpl buffer;

    // when
    const uint32_t expected_size = encoder.computeCompactSize(values[i]);
    const uint32_t written = encoder.encodeCompact(values[i], buffer);

    // then
    ASSERT_EQ(written, i + 1);
    ASSERT_EQ(written, expected_size);
    absl::string_view data = {getRawData(buffer), 1024};
    // All bits in lower bytes need to be set.
    for (auto j = 0; j + 1 < i; ++j) {
      ASSERT_EQ(static_cast<uint8_t>(data[j]), 0xFF);
    }
    // Highest bit in last byte needs to be clear (end marker).
    ASSERT_EQ(static_cast<uint8_t>(data[i]), 0x7F);
  }
}

TEST(VarUInt32Deserializer, ShouldSerializeMaxUint32Properly) {
  // given
  Buffer::OwnedImpl buffer;

  // when
  const uint32_t value = std::numeric_limits<uint32_t>::max();
  const uint32_t result = encoder.encodeCompact(value, buffer);

  // then
  ASSERT_EQ(result, 5);
  absl::string_view data = {getRawData(buffer), 1024};
  ASSERT_EQ(static_cast<uint8_t>(data[0]), 0xFF); // Bits 1-7 (starting at 1).
  ASSERT_EQ(static_cast<uint8_t>(data[1]), 0xFF); // Bits 8-14.
  ASSERT_EQ(static_cast<uint8_t>(data[2]), 0xFF); // Bits 15-21.
  ASSERT_EQ(static_cast<uint8_t>(data[3]), 0xFF); // Bits 22-28.
  ASSERT_EQ(static_cast<uint8_t>(data[4]), 0x0F); // Bits 29-32.
}

TEST(VarUInt32Deserializer, ShouldThrowIfNoEndWith5Bytes) {
  // given
  VarUInt32Deserializer testee;
  Buffer::OwnedImpl buffer;

  // The buffer makes no sense, it's 5 times 0xFF, while varint encoding ensures that in the worst
  // case 5th byte has the highest bit clear.
  for (int i = 0; i < 5; ++i) {
    const uint8_t all_bits_set = 0xFF;
    buffer.add(&all_bits_set, sizeof(all_bits_set));
  }

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW_WITH_REGEX(testee.feed(data), EnvoyException, "is too long");
}

// Variable-length int32_t tests.

TEST(VarInt32Deserializer, ShouldDeserialize) {
  Buffer::OwnedImpl buffer;
  const char input[1] = {0};
  buffer.add(absl::string_view(input, sizeof(input)));
  const int32_t expected_value = 0;
  deserializeCompactAndCheckEquality<VarInt32Deserializer>(buffer, expected_value);
}

TEST(VarInt32Deserializer, ShouldDeserializeMinInt32) {
  Buffer::OwnedImpl buffer;
  const uint8_t input[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
  buffer.add(absl::string_view(reinterpret_cast<const char*>(input), sizeof(input)));
  const int32_t expected_value = std::numeric_limits<int32_t>::min();
  deserializeCompactAndCheckEquality<VarInt32Deserializer>(buffer, expected_value);
}

TEST(VarInt32Deserializer, ShouldDeserializeMaxInt32) {
  Buffer::OwnedImpl buffer;
  const uint8_t input[5] = {0xFE, 0xFF, 0xFF, 0xFF, 0x0F};
  buffer.add(absl::string_view(reinterpret_cast<const char*>(input), sizeof(input)));
  const int32_t expected_value = std::numeric_limits<int32_t>::max();
  deserializeCompactAndCheckEquality<VarInt32Deserializer>(buffer, expected_value);
}

// Variable-length int64_t tests.

TEST(VarInt64Deserializer, ShouldDeserialize) {
  Buffer::OwnedImpl buffer;
  const char input[1] = {0};
  buffer.add(absl::string_view(input, sizeof(input)));
  const int64_t expected_value = 0;
  deserializeCompactAndCheckEquality<VarInt64Deserializer>(buffer, expected_value);
}

TEST(VarInt64Deserializer, ShouldDeserializeMinInt64) {
  Buffer::OwnedImpl buffer;
  const uint8_t input[10] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
  buffer.add(absl::string_view(reinterpret_cast<const char*>(input), sizeof(input)));
  const int64_t expected_value = std::numeric_limits<int64_t>::min();
  deserializeCompactAndCheckEquality<VarInt64Deserializer>(buffer, expected_value);
}

TEST(VarInt64Deserializer, ShouldDeserializeMaxInt64) {
  Buffer::OwnedImpl buffer;
  const uint8_t input[10] = {0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
  buffer.add(absl::string_view(reinterpret_cast<const char*>(input), sizeof(input)));
  const int64_t expected_value = std::numeric_limits<int64_t>::max();
  deserializeCompactAndCheckEquality<VarInt64Deserializer>(buffer, expected_value);
}

TEST(VarInt64Deserializer, ShouldThrowIfNoEndWith10Bytes) {
  // given
  VarInt64Deserializer testee;
  Buffer::OwnedImpl buffer;

  // The buffer makes no sense, it's 10 times 0xFF, while varint encoding ensures that in the worst
  // case 10th byte has the highest bit clear.
  for (int i = 0; i < 10; ++i) {
    const uint8_t all_bits_set = 0xFF;
    buffer.add(&all_bits_set, sizeof(all_bits_set));
  }

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW_WITH_REGEX(testee.feed(data), EnvoyException, "is too long");
}

// String tests.

TEST(StringDeserializer, ShouldDeserialize) {
  const std::string value = "sometext";
  serializeThenDeserializeAndCheckEquality<StringDeserializer>(value);
}

TEST(StringDeserializer, ShouldDeserializeEmptyString) {
  const std::string value = "";
  serializeThenDeserializeAndCheckEquality<StringDeserializer>(value);
}

TEST(StringDeserializer, ShouldThrowOnInvalidLength) {
  // given
  StringDeserializer testee;
  Buffer::OwnedImpl buffer;

  int16_t len = -1; // STRING accepts length >= 0.
  encoder.encode(len, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Compact string tests.

TEST(CompactStringDeserializer, ShouldDeserialize) {
  const std::string value = "sometext";
  serializeCompactThenDeserializeAndCheckEquality<CompactStringDeserializer>(value);
}

TEST(CompactStringDeserializer, ShouldDeserializeEmptyString) {
  const std::string value = "";
  serializeCompactThenDeserializeAndCheckEquality<CompactStringDeserializer>(value);
}

TEST(CompactStringDeserializer, ShouldThrowOnInvalidLength) {
  // given
  CompactStringDeserializer testee;
  Buffer::OwnedImpl buffer;

  const uint32_t len = 0; // COMPACT_STRING requires length >= 1.
  encoder.encodeCompact(len, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Nullable string tests.

TEST(NullableStringDeserializer, ShouldDeserializeString) {
  // given
  const NullableString value{"sometext"};
  serializeThenDeserializeAndCheckEquality<NullableStringDeserializer>(value);
}

TEST(NullableStringDeserializer, ShouldDeserializeEmptyString) {
  // given
  const NullableString value{""};
  serializeThenDeserializeAndCheckEquality<NullableStringDeserializer>(value);
}

TEST(NullableStringDeserializer, ShouldDeserializeAbsentString) {
  // given
  const NullableString value = std::nullopt;
  serializeThenDeserializeAndCheckEquality<NullableStringDeserializer>(value);
}

TEST(NullableStringDeserializer, ShouldThrowOnInvalidLength) {
  // given
  NullableStringDeserializer testee;
  Buffer::OwnedImpl buffer;

  int16_t len = -2; // -1 is OK for NULLABLE_STRING.
  encoder.encode(len, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Nullable compact string tests.

TEST(NullableCompactStringDeserializer, ShouldDeserializeString) {
  // given
  const NullableString value{"sometext"};
  serializeCompactThenDeserializeAndCheckEquality<NullableCompactStringDeserializer>(value);
}

TEST(NullableCompactStringDeserializer, ShouldDeserializeEmptyString) {
  // given
  const NullableString value{""};
  serializeCompactThenDeserializeAndCheckEquality<NullableCompactStringDeserializer>(value);
}

TEST(NullableCompactStringDeserializer, ShouldDeserializeAbsentString) {
  // given
  const NullableString value = std::nullopt;
  serializeCompactThenDeserializeAndCheckEquality<NullableCompactStringDeserializer>(value);
}

// Byte array tests.

TEST(BytesDeserializer, ShouldDeserialize) {
  const Bytes value{'a', 'b', 'c', 'd'};
  serializeThenDeserializeAndCheckEquality<BytesDeserializer>(value);
}

TEST(BytesDeserializer, ShouldDeserializeEmptyBytes) {
  const Bytes value{};
  serializeThenDeserializeAndCheckEquality<BytesDeserializer>(value);
}

TEST(BytesDeserializer, ShouldThrowOnInvalidLength) {
  // given
  BytesDeserializer testee;
  Buffer::OwnedImpl buffer;

  const int32_t bytes_length = -1; // BYTES accepts length >= 0.
  encoder.encode(bytes_length, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Compact byte array tests.

TEST(CompactBytesDeserializer, ShouldDeserialize) {
  const Bytes value{'a', 'b', 'c', 'd'};
  serializeCompactThenDeserializeAndCheckEquality<CompactBytesDeserializer>(value);
}

TEST(CompactBytesDeserializer, ShouldDeserializeEmptyBytes) {
  const Bytes value{};
  serializeCompactThenDeserializeAndCheckEquality<CompactBytesDeserializer>(value);
}

TEST(CompactBytesDeserializer, ShouldThrowOnInvalidLength) {
  // given
  CompactBytesDeserializer testee;
  Buffer::OwnedImpl buffer;

  const uint32_t bytes_length = 0; // COMPACT_BYTES requires length >= 1.
  encoder.encodeCompact(bytes_length, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Nullable byte array tests.

TEST(NullableBytesDeserializer, ShouldDeserialize) {
  const NullableBytes value{{'a', 'b', 'c', 'd'}};
  serializeThenDeserializeAndCheckEquality<NullableBytesDeserializer>(value);
}

TEST(NullableBytesDeserializer, ShouldDeserializeEmptyBytes) {
  // gcc refuses to initialize optional with empty vector with value{{}}
  const NullableBytes value = {{}};
  serializeThenDeserializeAndCheckEquality<NullableBytesDeserializer>(value);
}

TEST(NullableBytesDeserializer, ShouldDeserializeNullBytes) {
  const NullableBytes value = std::nullopt;
  serializeThenDeserializeAndCheckEquality<NullableBytesDeserializer>(value);
}

TEST(NullableBytesDeserializer, ShouldThrowOnInvalidLength) {
  // given
  NullableBytesDeserializer testee;
  Buffer::OwnedImpl buffer;

  const int32_t bytes_length = -2; // -1 is OK for NULLABLE_BYTES.
  encoder.encode(bytes_length, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Nullable compact byte-array tests.

TEST(NullableCompactBytesDeserializer, ShouldDeserialize) {
  const NullableBytes value{{'a', 'b', 'c', 'd'}};
  serializeCompactThenDeserializeAndCheckEquality<NullableCompactBytesDeserializer>(value);
}

TEST(NullableCompactBytesDeserializer, ShouldDeserializeEmptyBytes) {
  const NullableBytes value = {{}};
  serializeCompactThenDeserializeAndCheckEquality<NullableCompactBytesDeserializer>(value);
}

TEST(NullableCompactBytesDeserializer, ShouldDeserializeNullBytes) {
  const NullableBytes value = std::nullopt;
  serializeCompactThenDeserializeAndCheckEquality<NullableCompactBytesDeserializer>(value);
}

// Generic-array tests.

TEST(ArrayDeserializer, ShouldConsumeCorrectAmountOfData) {
  const std::vector<std::string> value{{"aaa", "bbbbb", "cc", "d", "e", "ffffffff"}};
  serializeThenDeserializeAndCheckEquality<ArrayDeserializer<StringDeserializer>>(value);
}

TEST(ArrayDeserializer, ShouldThrowOnInvalidLength) {
  // given
  ArrayDeserializer<StringDeserializer> testee;
  Buffer::OwnedImpl buffer;

  const int32_t len = -1; // ARRAY accepts length >= 0.
  encoder.encode(len, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Compact generic-array tests.

TEST(CompactArrayDeserializer, ShouldConsumeCorrectAmountOfData) {
  const std::vector<int32_t> value{{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13}};
  serializeCompactThenDeserializeAndCheckEquality<CompactArrayDeserializer<Int32Deserializer>>(
      value);
}

TEST(CompactArrayDeserializer, ShouldThrowOnInvalidLength) {
  // given
  CompactArrayDeserializer<Int8Deserializer> testee;
  Buffer::OwnedImpl buffer;

  const uint32_t len = 0; // COMPACT_ARRAY accepts length >= 1.
  encoder.encodeCompact(len, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Nullable generic-array tests.

TEST(NullableArrayDeserializer, ShouldConsumeCorrectAmountOfData) {
  const NullableArray<std::string> value{{"aaa", "bbbbb", "cc", "d", "e", "ffffffff"}};
  serializeThenDeserializeAndCheckEquality<NullableArrayDeserializer<StringDeserializer>>(value);
}

TEST(NullableArrayDeserializer, ShouldConsumeNullArray) {
  const NullableArray<std::string> value = std::nullopt;
  serializeThenDeserializeAndCheckEquality<NullableArrayDeserializer<StringDeserializer>>(value);
}

TEST(NullableArrayDeserializer, ShouldThrowOnInvalidLength) {
  // given
  NullableArrayDeserializer<StringDeserializer> testee;
  Buffer::OwnedImpl buffer;

  const int32_t len = -2; // -1 is OK for NULLABLE_ARRAY.
  encoder.encode(len, buffer);

  absl::string_view data = {getRawData(buffer), 1024};

  // when
  // then
  EXPECT_THROW(testee.feed(data), EnvoyException);
}

// Nullable compact generic-array tests.

TEST(NullableCompactArrayDeserializer, ShouldConsumeCorrectAmountOfData) {
  const NullableArray<int32_t> value{{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13}};
  serializeCompactThenDeserializeAndCheckEquality<
      NullableCompactArrayDeserializer<Int32Deserializer>>(value);
}

TEST(NullableCompactArrayDeserializer, ShouldConsumeNullArray) {
  const NullableArray<int32_t> value = std::nullopt;
  serializeCompactThenDeserializeAndCheckEquality<
      NullableCompactArrayDeserializer<Int32Deserializer>>(value);
}

TEST(NullableCompactArrayDeserializer, ShouldConsumeCorrectAmountOfDataForLargeInput) {
  std::vector<int32_t> raw;
  raw.reserve(4096);
  for (int32_t i = 0; i < 4096; ++i) {
    raw.push_back(i);
  }
  const NullableArray<int32_t> value{raw};
  serializeCompactThenDeserializeAndCheckEquality<
      NullableCompactArrayDeserializer<Int32Deserializer>>(value);
}

// The length is provided by the peer, so nothing can be allocated for elements or bytes that have
// not been received.

template <typename DeserializerType> void feedMaxLength(const bool compact) {
  // given
  DeserializerType testee;
  Buffer::OwnedImpl buffer;
  uint32_t written = compact ? encoder.encodeCompact(std::numeric_limits<uint32_t>::max(), buffer)
                             : encoder.encode(std::numeric_limits<int32_t>::max(), buffer);
  written += encoder.encode(static_cast<int32_t>(42), buffer);
  absl::string_view data = {getRawData(buffer), written};

  // when
  const uint32_t consumed = testee.feed(data);

  // then
  EXPECT_EQ(consumed, written);
  EXPECT_FALSE(testee.ready());
}

TEST(ArrayDeserializers, ShouldNotAllocateMissingElements) {
  feedMaxLength<ArrayDeserializer<Int32Deserializer>>(false);
  feedMaxLength<NullableArrayDeserializer<Int32Deserializer>>(false);
  feedMaxLength<CompactArrayDeserializer<Int32Deserializer>>(true);
  feedMaxLength<NullableCompactArrayDeserializer<Int32Deserializer>>(true);
}

TEST(BytesDeserializers, ShouldNotAllocateMissingBytes) {
  feedMaxLength<BytesDeserializer>(false);
  feedMaxLength<NullableBytesDeserializer>(false);
  feedMaxLength<CompactBytesDeserializer>(true);
  feedMaxLength<NullableCompactBytesDeserializer>(true);
  feedMaxLength<CompactStringDeserializer>(true);
  feedMaxLength<NullableCompactStringDeserializer>(true);
}

// Nullable struct.

using ExampleNSD = NullableStructDeserializer<Int32Deserializer>;

TEST(NullableStructDeserializer, ShouldConsumeCorrectAmountOfData) {
  const ExampleNSD::ResponseType value = {42};
  serializeThenDeserializeAndCheckEquality<ExampleNSD>(value);
}

TEST(NullableStructDeserializer, ShouldConsumeNullStruct) {
  const ExampleNSD::ResponseType value = std::nullopt;
  serializeThenDeserializeAndCheckEquality<ExampleNSD>(value);
}

// UUID.

TEST(UuidDeserializer, ShouldDeserialize) {
  const Uuid value = {13, 42};
  serializeThenDeserializeAndCheckEquality<UuidDeserializer>(value);
}

// Tagged fields.

TEST(TaggedFieldDeserializer, ShouldConsumeCorrectAmountOfData) {
  const TaggedField value{200, Bytes{1, 2, 3, 4, 5, 6}};
  serializeCompactThenDeserializeAndCheckEquality<TaggedFieldDeserializer>(value);
}

TEST(TaggedFieldDeserializer, ShouldConsumeEmptyData) {
  const TaggedField value{0, Bytes{}};
  serializeCompactThenDeserializeAndCheckEquality<TaggedFieldDeserializer>(value);
}

TEST(TaggedFieldDeserializer, ShouldConsumeDataInChunks) {
  const TaggedField value{42, Bytes{10, 20, 30, 40, 50}};
  serializeCompactThenDeserializeAndCheckEqualityWithChunks<TaggedFieldDeserializer>(value);
}

TEST(TaggedFieldDeserializer, ShouldThrowOnExcessiveDataLength) {
  // given
  TaggedFieldDeserializer testee;
  Buffer::OwnedImpl buffer;

  const uint32_t tag = 0;
  encoder.encodeCompact(tag, buffer);
  const uint32_t oversized_length = TaggedFieldDeserializer::MAX_TAGGED_FIELD_DATA_SIZE + 1;
  encoder.encodeCompact(oversized_length, buffer);

  absl::string_view data = {getRawData(buffer), buffer.length()};

  // when, then
  EXPECT_THROW_WITH_REGEX(testee.feed(data), EnvoyException, "exceeds maximum allowed");
}

TEST(TaggedFieldDeserializer, ShouldAcceptDataLengthAtLimit) {
  // given
  TaggedFieldDeserializer testee;
  Buffer::OwnedImpl buffer;

  const uint32_t tag = 0;
  encoder.encodeCompact(tag, buffer);
  const uint32_t max_length = TaggedFieldDeserializer::MAX_TAGGED_FIELD_DATA_SIZE;
  encoder.encodeCompact(max_length, buffer);

  absl::string_view data = {getRawData(buffer), buffer.length()};

  // when, then
  EXPECT_NO_THROW(testee.feed(data));
  ASSERT_EQ(testee.ready(), false);
}

TEST(TaggedFieldsDeserializer, ShouldConsumeCorrectAmountOfData) {
  std::vector<TaggedField> fields;
  for (uint32_t i = 0; i < 10; ++i) {
    const TaggedField tagged_field = {i, Bytes{1, 2, 3, 4}};
    fields.push_back(tagged_field);
  }
  const TaggedFields value{fields};
  serializeCompactThenDeserializeAndCheckEquality<TaggedFieldsDeserializer>(value);
}

TEST(TaggedFieldsDeserializer, ShouldConsumeZeroFields) {
  const TaggedFields value{{}};
  serializeCompactThenDeserializeAndCheckEquality<TaggedFieldsDeserializer>(value);
}

TEST(TaggedFieldsDeserializer, ShouldThrowOnExcessiveFieldCount) {
  // given
  TaggedFieldsDeserializer testee;
  Buffer::OwnedImpl buffer;

  const uint32_t oversized_count = TaggedFieldsDeserializer::MAX_TAGGED_FIELD_COUNT + 1;
  encoder.encodeCompact(oversized_count, buffer);

  absl::string_view data = {getRawData(buffer), buffer.length()};

  // when, then
  EXPECT_THROW_WITH_REGEX(testee.feed(data), EnvoyException, "exceeds maximum allowed");
}

TEST(TaggedFieldsDeserializer, ShouldAcceptFieldCountAtLimit) {
  // given
  TaggedFieldsDeserializer testee;
  Buffer::OwnedImpl buffer;

  const uint32_t max_count = TaggedFieldsDeserializer::MAX_TAGGED_FIELD_COUNT;
  encoder.encodeCompact(max_count, buffer);

  absl::string_view data = {getRawData(buffer), buffer.length()};

  // when, then
  EXPECT_NO_THROW(testee.feed(data));
  ASSERT_EQ(testee.ready(), false);
}

// Just a helper to write shorter tests.
template <typename T> Bytes toBytes(uint32_t fn(const T arg, Bytes& out), const T arg) {
  Bytes res;
  fn(arg, res);
  return res;
}

TEST(VarlenUtils, ShouldEncodeUnsignedVarInt) {
  const auto testee = VarlenUtils::writeUnsignedVarint;
  ASSERT_EQ(toBytes<uint32_t>(testee, 0), Bytes({0x00}));
  ASSERT_EQ(toBytes<uint32_t>(testee, 1), Bytes({0x01}));
  ASSERT_EQ(toBytes<uint32_t>(testee, 127), Bytes({0x7f}));
  ASSERT_EQ(toBytes<uint32_t>(testee, 128), Bytes({0x80, 0x01}));
  ASSERT_EQ(toBytes<uint32_t>(testee, 2147483647), Bytes({0xFF, 0xFF, 0xFF, 0xFF, 0x07}));
  ASSERT_EQ(toBytes<uint32_t>(testee, std::numeric_limits<uint32_t>::max()),
            Bytes({0xFF, 0xFF, 0xFF, 0xFF, 0x0F}));
}

TEST(VarlenUtils, ShouldEncodeSignedVarInt) {
  const auto testee = VarlenUtils::writeVarint;
  ASSERT_EQ(toBytes<int32_t>(testee, 0), Bytes({0x00}));
  ASSERT_EQ(toBytes<int32_t>(testee, 1), Bytes({0x02}));
  ASSERT_EQ(toBytes<int32_t>(testee, 63), Bytes({0x7e}));
  ASSERT_EQ(toBytes<int32_t>(testee, 64), Bytes({0x80, 0x01}));
  ASSERT_EQ(toBytes<int32_t>(testee, -1), Bytes({0x01}));
  ASSERT_EQ(toBytes<int32_t>(testee, std::numeric_limits<int32_t>::min()),
            Bytes({0xFF, 0xFF, 0xFF, 0xFF, 0x0F}));
  ASSERT_EQ(toBytes<int32_t>(testee, std::numeric_limits<int32_t>::max()),
            Bytes({0xFE, 0xFF, 0xFF, 0xFF, 0x0F}));
}

TEST(VarlenUtils, ShouldEncodeVarLong) {
  const auto testee = VarlenUtils::writeVarlong;
  ASSERT_EQ(toBytes<int64_t>(testee, 0), Bytes({0x00}));
  ASSERT_EQ(toBytes<int64_t>(testee, 1), Bytes({0x02}));
  ASSERT_EQ(toBytes<int64_t>(testee, 63), Bytes({0x7e}));
  ASSERT_EQ(toBytes<int64_t>(testee, 64), Bytes({0x80, 0x01}));
  ASSERT_EQ(toBytes<int64_t>(testee, -1), Bytes({0x01}));
  ASSERT_EQ(toBytes<int64_t>(testee, std::numeric_limits<int64_t>::min()),
            Bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}));
  ASSERT_EQ(toBytes<int64_t>(testee, std::numeric_limits<int64_t>::max()),
            Bytes({0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}));
}

} // namespace SerializationTest
} // namespace Kafka
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
