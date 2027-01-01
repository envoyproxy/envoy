#include "envoy/config/core/v3/base.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/extensions/filters/common/lua/wrappers.h"

#include "test/extensions/filters/common/lua/lua_wrappers.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Lua {
namespace {

// Test helper that invokes MetadataMapHelper::loadValue() on the value at the top of the Lua stack.
// It is registered as a Lua global so tests can drive loadValue() from within a coroutine (i.e. in
// Lua's protected mode) and observe the error status raised via luaL_error. It raises the error
// the same way the DECLARE_LUA_FUNCTION_EX() thunk does: the status is destroyed before the call
// that unwinds the C++ stack.
int luaLoadValue(lua_State* state) {
  LuaErrorMessage& error_message = LuaErrorMessage::threadLocal();
  {
    const absl::StatusOr<Protobuf::Value> value = MetadataMapHelper::loadValue(state);
    if (value.ok()) {
      return 0;
    }
    error_message.set(value.status().message());
  }
  return luaL_error(state, "%s", error_message.c_str());
}

class LuaBufferWrapperTest : public LuaWrappersTestBase<BufferWrapper> {};

class LuaSslConnectionWrapperTest : public LuaWrappersTestBase<SslConnectionWrapper> {};

class LuaMetadataMapWrapperTest : public LuaWrappersTestBase<MetadataMapWrapper> {
public:
  void setup(const std::string& script) override {
    LuaWrappersTestBase<MetadataMapWrapper>::setup(script);
    state_->registerType<MetadataMapIterator>();
  }

  envoy::config::core::v3::Metadata parseMetadataFromYaml(const std::string& yaml_string) {
    envoy::config::core::v3::Metadata metadata;
    TestUtility::loadFromYaml(yaml_string, metadata);
    return metadata;
  }
};

class LuaConnectionWrapperTest : public LuaWrappersTestBase<ConnectionWrapper> {
public:
  void setup(const std::string& script) override {
    LuaWrappersTestBase<ConnectionWrapper>::setup(script);
    state_->registerType<SslConnectionWrapper>();
    ssl_ = std::make_shared<NiceMock<Envoy::Ssl::MockConnectionInfo>>();
  }

protected:
  void expectSecureConnection(const bool secure) {
    const std::string SCRIPT{R"EOF(
      function callMe(object)
        if object:ssl() == nil then
          testPrint("plain")
        else
          testPrint("secure")
        end
        testPrint(type(object:ssl()))
      end
    )EOF"};
    setup(SCRIPT);

    // Setup secure connection via StreamInfo's downstreamAddressProvider.
    // Use ON_CALL for downstreamAddressProvider since it's called multiple times.
    ON_CALL(stream_info_, downstreamAddressProvider())
        .WillByDefault(ReturnRef(downstream_address_provider_));
    ON_CALL(downstream_address_provider_, sslConnection())
        .WillByDefault(Return(secure ? ssl_ : nullptr));

    ConnectionWrapper::create(coroutine_->luaState(), stream_info_);
    EXPECT_CALL(printer_, testPrint(secure ? "secure" : "plain"));
    EXPECT_CALL(printer_, testPrint(secure ? "userdata" : "nil"));
    EXPECT_OK(start("callMe"));
  }

  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  NiceMock<Network::MockConnectionInfoProvider> downstream_address_provider_;
  std::shared_ptr<NiceMock<Envoy::Ssl::MockConnectionInfo>> ssl_;
};

// Basic buffer wrapper methods test.
TEST_F(LuaBufferWrapperTest, Methods) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      testPrint(object:length())
      testPrint(object:getBytes(0, 2))
      testPrint(object:getBytes(6, 5))
      testPrint(object:setBytes("neverland"))
      testPrint(object:getBytes(0, 5))
    end
  )EOF"};

  setup(SCRIPT);
  Buffer::OwnedImpl data("hello world");
  Http::TestRequestHeaderMapImpl headers;
  BufferWrapper::create(coroutine_->luaState(), headers, data);
  EXPECT_CALL(printer_, testPrint("11"));
  EXPECT_CALL(printer_, testPrint("he"));
  EXPECT_CALL(printer_, testPrint("world"));
  EXPECT_CALL(printer_, testPrint("9"));
  EXPECT_CALL(printer_, testPrint("never"));
  EXPECT_OK(start("callMe"));
}

// setBytes() on the whole body sets the content-length to the new length. On a chunk it must not,
// because the content-length covers the whole body.
TEST_F(LuaBufferWrapperTest, SetBytesContentLength) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      object:setBytes("hello")
      testPrint(object:length())
    end
  )EOF"};

  const struct {
    bool is_chunk;
    std::string data;
    std::string expected_content_length;
  } cases[] = {
      {false, "hello world", "5"},
      {true, "hello world", ""},
      // The length of the body does not change.
      {true, "world", "100"},
  };
  for (const auto& test_case : cases) {
    setup(SCRIPT);
    Buffer::OwnedImpl data(test_case.data);
    Http::TestRequestHeaderMapImpl headers{{"content-length", "100"}};
    BufferWrapper::create(coroutine_->luaState(), headers, data, test_case.is_chunk);
    EXPECT_CALL(printer_, testPrint("5"));
    EXPECT_OK(start("callMe"));
    EXPECT_EQ(test_case.expected_content_length, headers.getContentLengthValue());
  }
}

// Invalid params for the buffer wrapper getBytes() call.
TEST_F(LuaBufferWrapperTest, GetBytesInvalidParams) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      object:getBytes(100, 100)
    end
  )EOF"};

  setup(SCRIPT);
  Buffer::OwnedImpl data("hello world");
  Http::TestRequestHeaderMapImpl headers;
  BufferWrapper::create(coroutine_->luaState(), headers, data);
  EXPECT_THAT(start("callMe"),
              StatusHelpers::HasStatusMessage("[string \"...\"]:3: index/length must be >= 0 and "
                                              "(index + length) must be <= buffer size"));
}

// Basic methods test for the metadata wrapper.
TEST_F(LuaMetadataMapWrapperTest, Methods) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      recipe = object:get("make.delicious.bread")

      testPrint(recipe["name"])
      testPrint(recipe["origin"])

      testPrint(tostring(recipe["lactose"]))
      testPrint(tostring(recipe["nut"]))

      testPrint(tostring(recipe["portion"]))
      testPrint(tostring(recipe["minutes"]))

      testPrint(recipe["butter"]["type"])
      testPrint(tostring(recipe["butter"]["expensive"]))

      for i, ingredient in ipairs(recipe["ingredients"]) do
        testPrint(ingredient)
      end

      testPrint(tostring(object:get("make.nothing")["value"]))

      local function nRetVals(...)
        return select('#',...)
      end

      testPrint(tostring(nRetVals(object:get("make.coffee"))))
    end
    )EOF"};

  testing::InSequence s;
  setup(SCRIPT);

  const std::string yaml = R"EOF(
    filter_metadata:
      envoy.filters.http.lua:
        make.delicious.bread:
          name: pulla
          origin: finland
          lactose: true
          nut: false
          portion: 5
          minutes: 30.5
          butter:
            type: grass_fed
            expensive: false
          ingredients:
            - flour
            - milk
        make.delicious.cookie:
          name: chewy
        make.nothing:
          name: nothing
          value: ~
        make.nothing1:
          name: nothing
          value: ~
    )EOF";

  envoy::config::core::v3::Metadata metadata = parseMetadataFromYaml(yaml);
  const auto filter_metadata = metadata.filter_metadata().at("envoy.filters.http.lua");
  MetadataMapWrapper::create(coroutine_->luaState(), filter_metadata);

  EXPECT_CALL(printer_, testPrint("pulla"));
  EXPECT_CALL(printer_, testPrint("finland"));

  EXPECT_CALL(printer_, testPrint("true"));
  EXPECT_CALL(printer_, testPrint("false"));

  EXPECT_CALL(printer_, testPrint("5"));
  EXPECT_CALL(printer_, testPrint("30.5"));

  EXPECT_CALL(printer_, testPrint("grass_fed"));
  EXPECT_CALL(printer_, testPrint("false"));

  EXPECT_CALL(printer_, testPrint("flour"));
  EXPECT_CALL(printer_, testPrint("milk"));

  EXPECT_CALL(printer_, testPrint("nil"));
  EXPECT_CALL(printer_, testPrint("0"));

  EXPECT_OK(start("callMe"));
}

// Iterate over the (unordered) underlying map.
class LuaMetadataMapWrapperOwnershipTest : public LuaMetadataMapWrapperTest,
                                           public testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(CopyOrBorrow, LuaMetadataMapWrapperOwnershipTest, testing::Bool());

// A wrapper built from a plain reference holds its own copy, and one built from `std::cref()` reads
// the caller's struct.
TEST_P(LuaMetadataMapWrapperOwnershipTest, SeesChangesOnlyWhenBorrowed) {
  const bool borrow = GetParam();
  setup(R"EOF(
    function callMe(object)
      testPrint(object:get("key"))
    end
  )EOF");

  Protobuf::Struct metadata;
  (*metadata.mutable_fields())["key"].set_string_value("at create");
  if (borrow) {
    MetadataMapWrapper::create(coroutine_->luaState(), std::cref(metadata));
  } else {
    MetadataMapWrapper::create(coroutine_->luaState(), metadata);
  }
  (*metadata.mutable_fields())["key"].set_string_value("after create");

  EXPECT_CALL(printer_, testPrint(borrow ? "after create" : "at create"));
  EXPECT_OK(start("callMe"));
}

TEST_F(LuaMetadataMapWrapperTest, Iterators) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      for key, value in pairs(object) do
        testPrint(string.format("'%s' '%s'", key, value["name"]))
      end
    end
    )EOF"};

  const std::string yaml = R"EOF(
    filter_metadata:
      envoy.filters.http.lua:
        make.delicious.bread:
          name: pulla
        make.delicious.cookie:
          name: chewy
        make.nothing0:
          name: nothing
          value: ~
        make.nothing1:
          name: nothing
          value: ~
        make.nothing2:
          name: nothing
          value: ~
    )EOF";

  // The underlying map is unordered.
  setup(SCRIPT);

  envoy::config::core::v3::Metadata metadata = parseMetadataFromYaml(yaml);
  const auto filter_metadata = metadata.filter_metadata().at("envoy.filters.http.lua");
  MetadataMapWrapper::create(coroutine_->luaState(), filter_metadata);

  EXPECT_CALL(printer_, testPrint("'make.delicious.bread' 'pulla'"));
  EXPECT_CALL(printer_, testPrint("'make.delicious.cookie' 'chewy'"));
  EXPECT_CALL(printer_, testPrint("'make.nothing0' 'nothing'"));
  EXPECT_CALL(printer_, testPrint("'make.nothing1' 'nothing'"));
  EXPECT_CALL(printer_, testPrint("'make.nothing2' 'nothing'"));

  EXPECT_OK(start("callMe"));
}

// Don't finish iteration.
TEST_F(LuaMetadataMapWrapperTest, DontFinishIteration) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      iterator = pairs(object)
      key, value = iterator()
      iterator2 = pairs(object)
    end
  )EOF"};

  testing::InSequence s;
  setup(SCRIPT);

  const std::string yaml = R"EOF(
    filter_metadata:
      envoy.filters.http.lua:
        make.delicious.bread:
          name: pulla
        make.delicious.cookie:
          name: chewy
        make.nothing:
          name: nothing
    )EOF";

  envoy::config::core::v3::Metadata metadata = parseMetadataFromYaml(yaml);
  const auto filter_metadata = metadata.filter_metadata().at("envoy.filters.http.lua");
  MetadataMapWrapper::create(coroutine_->luaState(), filter_metadata);
  EXPECT_THAT(
      start("callMe"),
      StatusHelpers::HasStatusMessage(
          "[string \"...\"]:5: cannot create a second iterator before completing the first"));
}

TEST_F(LuaConnectionWrapperTest, Secure) {
  expectSecureConnection(true);
  expectSecureConnection(false);
}

// When no parsed subject peer certificate is available, parsedSubjectPeerCertificate() returns nil.
TEST_F(LuaSslConnectionWrapperTest, ParsedSubjectPeerCertificateEmpty) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      testPrint(tostring(object:parsedSubjectPeerCertificate()))
    end
  )EOF"};

  setup(SCRIPT);

  auto connection_info = std::make_shared<NiceMock<Envoy::Ssl::MockConnectionInfo>>();
  // By default the mock returns an empty ParsedX509NameOptConstRef, exercising the nil branch.
  SslConnectionWrapper::create(coroutine_->luaState(), *connection_info);
  EXPECT_CALL(printer_, testPrint("nil"));
  EXPECT_OK(start("callMe"));
}

// loadValue() rejects tables that are treated as structs but use non-string keys.
TEST_F(LuaMetadataMapWrapperTest, LoadValueNonStringKey) {
  const std::string SCRIPT{R"EOF(
    function callMe(object)
      loadValue({[true] = "value"})
    end
  )EOF"};

  setup(SCRIPT);
  lua_pushcclosure(coroutine_->luaState(), luaLoadValue, 0);
  lua_setglobal(coroutine_->luaState(), "loadValue");

  const std::string yaml = R"EOF(
    filter_metadata:
      envoy.filters.http.lua:
        make.delicious.bread:
          name: pulla
    )EOF";

  envoy::config::core::v3::Metadata metadata = parseMetadataFromYaml(yaml);
  const auto filter_metadata = metadata.filter_metadata().at("envoy.filters.http.lua");
  MetadataMapWrapper::create(coroutine_->luaState(), filter_metadata);
  EXPECT_THAT(start("callMe"),
              StatusHelpers::HasStatusMessage(testing::HasSubstr(
                  "unexpected type boolean in table key (only string keys are supported)")));
}

} // namespace
} // namespace Lua
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
