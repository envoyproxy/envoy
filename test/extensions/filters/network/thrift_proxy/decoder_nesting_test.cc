#include <algorithm>
#include <memory>
#include <vector>

#include "envoy/common/exception.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/extensions/filters/network/thrift_proxy/binary_protocol_impl.h"
#include "source/extensions/filters/network/thrift_proxy/compact_protocol_impl.h"
#include "source/extensions/filters/network/thrift_proxy/decoder.h"

#include "test/extensions/filters/network/thrift_proxy/mocks.h"
#include "test/extensions/filters/network/thrift_proxy/utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::StrictMock;
using testing::Values;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace ThriftProxy {
namespace {

class DecoderNestingLimitTest : public testing::TestWithParam<ProtocolType> {
protected:
  ProtocolPtr makeProtocol() {
    if (GetParam() == ProtocolType::Binary) {
      return std::make_unique<BinaryProtocolImpl>();
    }
    return std::make_unique<CompactProtocolImpl>();
  }

  std::vector<FieldType> nestedTypes(FieldType type, uint32_t depth) {
    std::vector<FieldType> types(depth, type);
    types.front() = FieldType::Struct;
    return types;
  }

  std::vector<FieldType> mixedTypes(uint32_t depth) {
    const std::vector<FieldType> cycle{FieldType::Struct, FieldType::List, FieldType::Map,
                                       FieldType::Set};
    std::vector<FieldType> types;
    for (uint32_t i = 0; i < depth; ++i) {
      types.push_back(cycle[i % cycle.size()]);
    }
    return types;
  }

  void writeValue(Protocol& protocol, Buffer::Instance& buffer, const std::vector<FieldType>& types,
                  uint32_t index, uint32_t siblings) {
    const FieldType child_type = index + 1 == types.size() ? FieldType::I32 : types[index + 1];
    auto write_child = [&]() {
      if (child_type == FieldType::I32) {
        protocol.writeInt32(buffer, 42);
      } else {
        writeValue(protocol, buffer, types, index + 1, 1);
      }
    };

    switch (types[index]) {
    case FieldType::Struct:
      protocol.writeStructBegin(buffer, "");
      for (uint32_t i = 0; i < siblings; ++i) {
        protocol.writeFieldBegin(buffer, "", child_type, i + 1);
        write_child();
        protocol.writeFieldEnd(buffer);
      }
      protocol.writeFieldBegin(buffer, "", FieldType::Stop, 0);
      protocol.writeStructEnd(buffer);
      break;
    case FieldType::List:
      protocol.writeListBegin(buffer, child_type, 1);
      write_child();
      protocol.writeListEnd(buffer);
      break;
    case FieldType::Map:
      protocol.writeMapBegin(buffer, FieldType::I32, child_type, 1);
      protocol.writeInt32(buffer, 0);
      write_child();
      protocol.writeMapEnd(buffer);
      break;
    case FieldType::Set:
      protocol.writeSetBegin(buffer, child_type, 1);
      write_child();
      protocol.writeSetEnd(buffer);
      break;
    default:
      PANIC("unexpected nesting test type");
    }
  }

  void checkMessage(const std::vector<FieldType>& types, bool rejected, bool fragmented = false,
                    uint32_t siblings = 1) {
    auto encoder = makeProtocol();
    auto protocol = makeProtocol();
    auto metadata = std::make_shared<MessageMetadata>();
    metadata->setMethodName("nesting");
    metadata->setMessageType(MessageType::Call);
    metadata->setSequenceId(1);

    Buffer::OwnedImpl wire;
    encoder->writeMessageBegin(wire, *metadata);
    writeValue(*encoder, wire, types, 0, siblings);
    encoder->writeMessageEnd(wire);

    // Only aggregate callbacks within the limit may run. In particular, a struct field that
    // introduces the excessive level must be rejected before fieldBegin can construct its value.
    std::vector<FieldType> accepted{FieldType::Struct};
    for (uint32_t i = 0; i < siblings; ++i) {
      accepted.insert(accepted.end(), types.begin() + 1,
                      rejected ? types.begin() + 64 : types.end());
    }
    auto count = [&](FieldType type) { return std::count(accepted.begin(), accepted.end(), type); };
    const auto structs = count(FieldType::Struct);
    const auto lists = count(FieldType::List);
    const auto maps = count(FieldType::Map);
    const auto sets = count(FieldType::Set);
    const auto fields =
        structs + siblings - 1 - (rejected && accepted.back() == FieldType::Struct ? 1 : 0);

    StrictMock<MockDecoderEventHandler> handler;
    NiceMock<MockDecoderCallbacks> callbacks;
    EXPECT_CALL(handler, messageBegin(_)).WillOnce(Return(FilterStatus::Continue));
    auto expect_count = [](auto& expectation, int count) {
      expectation.Times(count);
      if (count > 0) {
        expectation.WillRepeatedly(Return(FilterStatus::Continue));
      }
    };
    expect_count(EXPECT_CALL(handler, structBegin(_)), structs);
    expect_count(EXPECT_CALL(handler, listBegin(_, _)), lists);
    expect_count(EXPECT_CALL(handler, mapBegin(_, _, _)), maps);
    expect_count(EXPECT_CALL(handler, setBegin(_, _)), sets);
    expect_count(EXPECT_CALL(handler, fieldBegin(_, _, _)), fields);
    expect_count(EXPECT_CALL(handler, int32Value(_)), maps + (rejected ? 0 : siblings));
    expect_count(EXPECT_CALL(handler, structEnd()), rejected ? 0 : structs);
    expect_count(EXPECT_CALL(handler, listEnd()), rejected ? 0 : lists);
    expect_count(EXPECT_CALL(handler, mapEnd()), rejected ? 0 : maps);
    expect_count(EXPECT_CALL(handler, setEnd()), rejected ? 0 : sets);
    expect_count(EXPECT_CALL(handler, fieldEnd()), rejected ? 0 : fields);
    expect_count(EXPECT_CALL(handler, messageEnd()), rejected ? 0 : 1);

    DecoderStateMachine machine(*protocol, metadata, handler, callbacks);
    auto decode = [&]() {
      if (!fragmented) {
        return machine.run(wire);
      }
      Buffer::OwnedImpl buffer;
      ProtocolState state = ProtocolState::WaitForData;
      while (wire.length() > 0) {
        buffer.move(wire, 1);
        state = machine.run(buffer);
      }
      return state;
    };
    if (rejected) {
      EXPECT_THROW_WITH_MESSAGE(decode(), EnvoyException, "thrift nesting depth exceeds limit 64");
    } else {
      EXPECT_EQ(ProtocolState::Done, decode());
    }
  }
};

INSTANTIATE_TEST_SUITE_P(Protocols, DecoderNestingLimitTest,
                         Values(ProtocolType::Binary, ProtocolType::Compact),
                         [](const testing::TestParamInfo<ProtocolType>& params) {
                           return protocolNameForTest(params.param);
                         });

TEST_P(DecoderNestingLimitTest, AcceptsDepthLimit) {
  for (const FieldType type :
       {FieldType::Struct, FieldType::List, FieldType::Map, FieldType::Set}) {
    SCOPED_TRACE(fieldTypeToString(type));
    checkMessage(nestedTypes(type, 64), false);
  }
  checkMessage(mixedTypes(64), false);
}

TEST_P(DecoderNestingLimitTest, RejectsExcessiveDepthBeforeNestedCallbacks) {
  for (const FieldType type :
       {FieldType::Struct, FieldType::List, FieldType::Map, FieldType::Set}) {
    SCOPED_TRACE(fieldTypeToString(type));
    checkMessage(nestedTypes(type, 65), true);
  }
  checkMessage(mixedTypes(65), true);
}

TEST_P(DecoderNestingLimitTest, FragmentedInputCountsEachLevelOnce) {
  checkMessage(mixedTypes(64), false, true);
  checkMessage(mixedTypes(65), true, true);
}

TEST_P(DecoderNestingLimitTest, RuntimeGuardAllowsLegacyNesting) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.thrift_decoder_nesting_limit", "false"}});

  for (const FieldType type :
       {FieldType::Struct, FieldType::List, FieldType::Map, FieldType::Set}) {
    SCOPED_TRACE(fieldTypeToString(type));
    checkMessage(nestedTypes(type, 65), false);
  }
  checkMessage(mixedTypes(65), false, true);
}

TEST_P(DecoderNestingLimitTest, ReleasesDepthForSiblingValues) {
  checkMessage(mixedTypes(64), false, false, 2);
}

} // namespace
} // namespace ThriftProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
