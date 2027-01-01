#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "source/extensions/filters/http/proto_message_extraction/extractor_impl.h"
#include "source/extensions/filters/http/proto_message_extraction/filter.h"
#include "source/extensions/filters/http/proto_message_extraction/filter_config.h"

#include "test/extensions/filters/http/grpc_field_extraction/message_converter/message_converter_test_lib.h"
#include "test/mocks/http/mocks.h"
#include "test/proto/apikeys.pb.h"
#include "test/test_common/environment.h"
#include "test/test_common/utility.h"

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ProtoMessageExtraction {
namespace {

using ::apikeys::ApiKey;
using ::apikeys::CreateApiKeyRequest;
using ::envoy::extensions::filters::http::proto_message_extraction::v3::
    ProtoMessageExtractionConfig;
using ::Envoy::Extensions::HttpFilters::GrpcFieldExtraction::checkSerializedData;
using ::Envoy::Http::MockStreamDecoderFilterCallbacks;
using ::Envoy::Http::MockStreamEncoderFilterCallbacks;
using ::Envoy::Http::TestRequestHeaderMapImpl;
using ::Envoy::Http::TestResponseHeaderMapImpl;
using ::Envoy::Protobuf::Struct;
using ::testing::Eq;

constexpr absl::string_view kFilterName = "envoy.filters.http.proto_message_extraction";

constexpr absl::string_view kExpectedRequestExtractedResult = R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "parent"
              value {
                string_value: "project-id"
              }
            }
          }
        }
      }
    }
  }
}
)pb";

constexpr absl::string_view kExpectedResponseExtractedResult = R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "name"
              value {
                string_value: "apikey-name"
              }
            }
          }
        }
      }
    }
  }
}
)pb";

void checkProtoStruct(Envoy::Protobuf::Struct got, absl::string_view expected_in_pbtext) {
  Envoy::Protobuf::Struct expected;
  ASSERT_THAT(Envoy::Protobuf::TextFormat::ParseFromString(expected_in_pbtext, &expected), true);
  EXPECT_THAT(Envoy::TestUtility::protoEqual(got, expected, true), true)
      << "got:\n"
      << got.DebugString() << "expected:\n"
      << expected_in_pbtext;
}

void splitBuffer(Envoy::Buffer::InstancePtr& data, uint32_t start_size, uint32_t middle_size,
                 Envoy::Buffer::OwnedImpl& start, Envoy::Buffer::OwnedImpl& middle,
                 Envoy::Buffer::OwnedImpl& end) {
  start.move(*data, start_size);
  middle.move(*data, middle_size);
  end.move(*data);
  EXPECT_EQ(data->length(), 0);
}

class FilterTestBase : public ::testing::Test {
protected:
  FilterTestBase() : api_(Envoy::Api::createApiForTest()) {}

  void setUp(absl::string_view config = "") {
    ASSERT_THAT(Envoy::Protobuf::TextFormat::ParseFromString(
                    config.empty() ? protoConfig() : config, &proto_config_),
                true);

    *proto_config_.mutable_data_source()->mutable_inline_bytes() =
        api_->fileSystem()
            .fileReadToEnd(Envoy::TestEnvironment::runfilesPath("test/proto/apikeys.descriptor"))
            .value();

    ON_CALL(mock_decoder_callbacks_, bufferLimit()).WillByDefault(testing::Return(UINT32_MAX));

    ON_CALL(mock_encoder_callbacks_, bufferLimit()).WillByDefault(testing::Return(UINT32_MAX));

    absl::Status creation_status = absl::OkStatus();
    filter_config_ = std::make_unique<FilterConfig>(
        proto_config_, std::make_unique<ExtractorFactoryImpl>(), *api_, creation_status);
    ASSERT_TRUE(creation_status.ok());

    filter_ = std::make_unique<Filter>(*filter_config_);
    filter_->setDecoderFilterCallbacks(mock_decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(mock_encoder_callbacks_);
  }

  void TearDown() override {
    // Test onDestroy doesn't crash.
    filter_->PassThroughDecoderFilter::onDestroy();
    filter_->PassThroughEncoderFilter::onDestroy();
  }

  virtual std::string protoConfig() {
    return R"pb(
      mode: FIRST_AND_LAST
      extraction_by_method: {
        key: "apikeys.ApiKeys.CreateApiKey"
        value: {
          request_extraction_by_field: { key: "parent" value: EXTRACT }
          response_extraction_by_field: { key: "name" value: EXTRACT }
        }
      }
    )pb";
  }

  Envoy::Api::ApiPtr api_;
  std::string config_;
  ProtoMessageExtractionConfig proto_config_;
  std::unique_ptr<FilterConfig> filter_config_;
  testing::NiceMock<MockStreamDecoderFilterCallbacks> mock_decoder_callbacks_;
  testing::NiceMock<MockStreamEncoderFilterCallbacks> mock_encoder_callbacks_;
  std::unique_ptr<Filter> filter_;
};

apikeys::CreateApiKeyRequest makeCreateApiKeyRequest(absl::string_view pb = R"pb(
      parent: "project-id"
      key: {
        display_name: "Display Name"
        current_key: "current-key"
        create_time { seconds: 1684306560 nanos: 0 }
        update_time { seconds: 1684306560 nanos: 0 }
        location: "global"
        kms_key: "projects/my-project/locations/my-location"
        expire_time { seconds: 1715842560 nanos: 0 }
      }
    )pb") {
  apikeys::CreateApiKeyRequest request;
  std::ignore = Envoy::Protobuf::TextFormat::ParseFromString(pb, &request);
  return request;
}

apikeys::ApiKey makeCreateApiKeyResponse(absl::string_view pb = R"pb(
  name: "apikey-name"
  display_name: "Display Name"
  current_key: "current-key"
  create_time { seconds: 1684306560 nanos: 0 }
  update_time { seconds: 1684306560 nanos: 0 }
  location: "global"
  kms_key: "projects/my-project/locations/my-location"
  expire_time { seconds: 1715842560 nanos: 0 }
)pb") {
  apikeys::ApiKey response;
  std::ignore = Envoy::Protobuf::TextFormat::ParseFromString(pb, &response);
  return response;
}

using FilterTestExtractOk = FilterTestBase;

TEST_F(FilterTestExtractOk, UnarySingleBuffer) {
  setUp();

  Envoy::Http::TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedRequestExtractedResult);
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedResponseExtractedResult);
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

TEST_F(FilterTestExtractOk, UnarySingleBufferWithMultipleFields) {
  setUp(R"pb(
      mode: FIRST_AND_LAST
      extraction_by_method: {
        key: "apikeys.ApiKeys.CreateApiKey"
        value: {
          request_extraction_by_field: { key: "parent" value: EXTRACT }
          request_extraction_by_field: { key: "key.display_name" value: EXTRACT }
          request_extraction_by_field: { key: "key.current_key" value: EXTRACT }
          response_extraction_by_field: { key: "name" value: EXTRACT }
          response_extraction_by_field: { key: "display_name" value: EXTRACT }
          response_extraction_by_field: { key: "current_key" value: EXTRACT }
        }
      }
    )pb");

  Envoy::Http::TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "key"
              value {
                struct_value {
                  fields {
                    key: "currentKey"
                    value {
                      string_value: "current-key"
                    }
                  }
                  fields {
                    key: "displayName"
                    value {
                      string_value: "Display Name"
                    }
                  }
                }
              }
            }
            fields {
              key: "parent"
              value {
                string_value: "project-id"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "currentKey"
              value {
                string_value: "current-key"
              }
            }
            fields {
              key: "displayName"
              value {
                string_value: "Display Name"
              }
            }
            fields {
              key: "name"
              value {
                string_value: "apikey-name"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

TEST_F(FilterTestExtractOk, UnarySingleBufferWithMultipleFieldsforResponseOnly) {
  setUp(R"pb(
      mode: FIRST_AND_LAST
      extraction_by_method: {
        key: "apikeys.ApiKeys.CreateApiKey"
        value: {
          response_extraction_by_field: { key: "name" value: EXTRACT }
          response_extraction_by_field: { key: "display_name" value: EXTRACT }
          response_extraction_by_field: { key: "current_key" value: EXTRACT }
        }
      }
    )pb");
  Envoy::Http::TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "currentKey"
              value {
                string_value: "current-key"
              }
            }
            fields {
              key: "displayName"
              value {
                string_value: "Display Name"
              }
            }
            fields {
              key: "name"
              value {
                string_value: "apikey-name"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

TEST_F(FilterTestExtractOk, EmptyFields) {
  setUp();
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest("");
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse("");
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

TEST_F(FilterTestExtractOk, UnaryMultipeBuffers) {
  setUp();
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  const uint32_t req_start_data_size = 3;
  const uint32_t req_middle_data_size = 4;

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  // Split into multiple buffers.
  Envoy::Buffer::OwnedImpl start_request_data;
  Envoy::Buffer::OwnedImpl middle_request_data;
  Envoy::Buffer::OwnedImpl end_request_data;
  splitBuffer(request_data, req_start_data_size, req_middle_data_size, start_request_data,
              middle_request_data, end_request_data);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer,
            filter_->decodeData(start_request_data, false));
  EXPECT_EQ(start_request_data.length(), 0);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer,
            filter_->decodeData(middle_request_data, false));
  EXPECT_EQ(middle_request_data.length(), 0);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedRequestExtractedResult);
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(end_request_data, true));

  // Inject data back and no data modification.
  checkSerializedData<CreateApiKeyRequest>(end_request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, true));

  const uint32_t resp_start_data_size = 1;
  const uint32_t resp_middle_data_size = 2;

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  // Split into multiple buffers.
  Envoy::Buffer::OwnedImpl start_response_data;
  Envoy::Buffer::OwnedImpl middle_response_data;
  Envoy::Buffer::OwnedImpl end_response_data;
  splitBuffer(response_data, resp_start_data_size, resp_middle_data_size, start_response_data,
              middle_response_data, end_response_data);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer,
            filter_->encodeData(start_response_data, false));
  EXPECT_EQ(start_response_data.length(), 0);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer,
            filter_->encodeData(middle_response_data, false));
  EXPECT_EQ(middle_response_data.length(), 0);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedResponseExtractedResult);
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(end_response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(end_response_data, {response});
}

TEST_F(FilterTestExtractOk, StreamingMultipleMessageSingleBuffer) {
  setUp(R"pb(
mode: FIRST_AND_LAST
extraction_by_method: {
  key: "apikeys.ApiKeys.CreateApiKeyInStream"
  value: {
    request_extraction_by_field: {
      key: "parent"
      value: EXTRACT
    }
    response_extraction_by_field: {
      key: "name"
      value: EXTRACT
    }
  }
}
    )pb");
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKeyInStream"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));
  CreateApiKeyRequest request1 = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data1 = Envoy::Grpc::Common::serializeToGrpcFrame(request1);
  CreateApiKeyRequest request2 = makeCreateApiKeyRequest(
      R"pb(
      parent: "from-req2"
)pb");
  Envoy::Buffer::InstancePtr request_data2 = Envoy::Grpc::Common::serializeToGrpcFrame(request2);
  CreateApiKeyRequest request3 = makeCreateApiKeyRequest(
      R"pb(
      parent: "from-req3"
)pb");
  Envoy::Buffer::InstancePtr request_data3 = Envoy::Grpc::Common::serializeToGrpcFrame(request3);

  // Split into multiple buffers.
  Envoy::Buffer::OwnedImpl request_data;
  request_data.move(*request_data1);
  request_data.move(*request_data2);
  request_data.move(*request_data3);
  EXPECT_EQ(request_data1->length(), 0);
  EXPECT_EQ(request_data2->length(), 0);
  EXPECT_EQ(request_data3->length(), 0);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(request_data, false));

  // Inject data back and no data modification.
  checkSerializedData<CreateApiKeyRequest>(request_data, {request1, request2, request3});

  // No op for the following messages.
  CreateApiKeyRequest request4 = makeCreateApiKeyRequest(
      R"pb(
      parent: "from-req4"
)pb");
  Envoy::Buffer::InstancePtr request_data4 = Envoy::Grpc::Common::serializeToGrpcFrame(request4);
  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, "envoy.filters.http.proto_message_extraction");
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "parent"
              value {
                string_value: "project-id"
              }
            }
          }
        }
      }
      fields {
        key: "last"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "parent"
              value {
                string_value: "from-req4"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data4, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data4, {request4});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, true));

  apikeys::ApiKey response1 = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data1 = Envoy::Grpc::Common::serializeToGrpcFrame(response1);
  apikeys::ApiKey response2 = makeCreateApiKeyResponse(
      R"pb(
  name: "apikey-name-2"
  display_name: "Display Name"
  current_key: "current-key"
  create_time { seconds: 1684306560 nanos: 0 }
  update_time { seconds: 1684306560 nanos: 0 }
  location: "global"
  kms_key: "projects/my-project/locations/my-location"
  expire_time { seconds: 1715842560 nanos: 0 }
)pb");
  Envoy::Buffer::InstancePtr response_data2 = Envoy::Grpc::Common::serializeToGrpcFrame(response2);
  apikeys::ApiKey response3 = makeCreateApiKeyResponse(
      R"pb(
  name: "apikey-name-3"
  display_name: "Display Name"
  current_key: "current-key"
  create_time { seconds: 1684306560 nanos: 0 }
  update_time { seconds: 1684306560 nanos: 0 }
  location: "global"
  kms_key: "projects/my-project/locations/my-location"
  expire_time { seconds: 1715842560 nanos: 0 }
)pb");
  Envoy::Buffer::InstancePtr response_data3 = Envoy::Grpc::Common::serializeToGrpcFrame(response3);

  // Split into multiple buffers.
  Envoy::Buffer::OwnedImpl response_data;
  response_data.move(*response_data1);
  response_data.move(*response_data2);
  response_data.move(*response_data3);
  EXPECT_EQ(response_data1->length(), 0);
  EXPECT_EQ(response_data2->length(), 0);
  EXPECT_EQ(response_data3->length(), 0);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(response_data, false));

  // Inject data back and no data modification.
  checkSerializedData<apikeys::ApiKey>(response_data, {response1, response2, response3});

  apikeys::ApiKey response4 = makeCreateApiKeyResponse(
      R"pb(
  name: "last-apikey-name"
  display_name: "Display Name"
  current_key: "current-key"
  create_time { seconds: 1684306560 nanos: 0 }
  update_time { seconds: 1684306560 nanos: 0 }
  location: "global"
  kms_key: "projects/my-project/locations/my-location"
  expire_time { seconds: 1715842560 nanos: 0 }
)pb");
  Envoy::Buffer::InstancePtr response_data4 = Envoy::Grpc::Common::serializeToGrpcFrame(response4);
  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, "envoy.filters.http.proto_message_extraction");
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "name"
              value {
                string_value: "apikey-name"
              }
            }
          }
        }
      }
      fields {
        key: "last"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "name"
              value {
                string_value: "last-apikey-name"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data4, true));
  checkSerializedData<apikeys::ApiKey>(*response_data4, {response4});
}

TEST_F(FilterTestExtractOk, RequestResponseWithTrailers) {
  setUp(R"pb(
      mode: FIRST_AND_LAST
      extraction_by_method: {
        key: "apikeys.ApiKeys.CreateApiKey"
        value: {
          request_extraction_by_field: { key: "key.display_name" value: EXTRACT }
          response_extraction_by_field: { key: "display_name" value: EXTRACT }
        }
      }
    )pb");
  Envoy::Http::TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "key"
              value {
                struct_value {
                  fields {
                    key: "displayName"
                    value {
                      string_value: "Display Name"
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  // Sending end_stream=false to indicate presence of trailers.
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, false));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "displayName"
              value {
                string_value: "Display Name"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  // Sending end_stream=false to indicate presence of trailers.
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, false));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

TEST_F(FilterTestExtractOk, ExtractCardinalityRepeatedComplexField) {
  setUp(R"pb(
    mode: FIRST_AND_LAST
    extraction_by_method: {
      key: "apikeys.ApiKeys.ListApiKeys"
      value: {
        response_extraction_by_field: { key: "keys" value: EXTRACT_REPEATED_CARDINALITY }
      }
    })pb");

  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/ListApiKeys"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ListApiKeysResponse response;
  response.add_keys();
  response.add_keys();

  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
            fields {
              key: "responses"
              value {
                struct_value {
                  fields {
                    key: "first"
                    value {
                      struct_value {
                        fields {
                          key: "@type"
                          value {
                            string_value: "type.googleapis.com/apikeys.ListApiKeysResponse"
                          }
                        }
                        fields {
                          key: "numResponseItems"
                          value {
                            string_value: "2"
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          )pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));
}

TEST_F(FilterTestExtractOk, ExtractRepeatedStringField) {
  setUp(R"pb(
    mode: FIRST_AND_LAST
    extraction_by_method: {
      key: "apikeys.ApiKeys.CreateApiKey"
      value: {
        response_extraction_by_field: { key: "repeated_string_field" value: EXTRACT }
      }
    })pb");

  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse(R"pb(
    repeated_string_field: "one"
    repeated_string_field: "two"
    repeated_string_field: "three"
  )pb");
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
            fields {
              key: "responses"
              value {
                struct_value {
                  fields {
                    key: "first"
                    value {
                      struct_value {
                        fields {
                          key: "@type"
                          value {
                            string_value: "type.googleapis.com/apikeys.ApiKey"
                          }
                        }
                        fields {
                          key: "repeatedStringField"
                          value {
                            list_value {
                              values {
                                string_value: "one"
                              }
                              values {
                                string_value: "two"
                              }
                              values {
                                string_value: "three"
                              }
                            }
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          )pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));
}

TEST_F(FilterTestExtractOk, ExtractCardinalityRepeatedStringField) {
  setUp(R"pb(
    mode: FIRST_AND_LAST
    extraction_by_method: {
      key: "apikeys.ApiKeys.CreateApiKey"
      value: {
        response_extraction_by_field: { key: "repeated_string_field" value: EXTRACT_REPEATED_CARDINALITY }
      }
    })pb");

  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse(R"pb(
    repeated_string_field: "one"
    repeated_string_field: "two"
    repeated_string_field: "three"
  )pb");
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
            fields {
              key: "responses"
              value {
                struct_value {
                  fields {
                    key: "first"
                    value {
                      struct_value {
                        fields {
                          key: "@type"
                          value {
                            string_value: "type.googleapis.com/apikeys.ApiKey"
                          }
                        }
                        fields {
                          key: "numResponseItems"
                          value {
                            string_value: "3"
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          )pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));
}

TEST_F(FilterTestExtractOk, ExtractCardinalityNonRepeatedField) {
  setUp(R"pb(
    mode: FIRST_AND_LAST
    extraction_by_method: {
      key: "apikeys.ApiKeys.CreateApiKey"
      value: {
        response_extraction_by_field: { key: "name" value: EXTRACT_REPEATED_CARDINALITY }
      }
    })pb");

  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse(R"pb(
    name: ""
  )pb");
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
            fields {
              key: "responses"
              value {
                struct_value {
                  fields {
                    key: "first"
                    value {
                      struct_value {
                        fields {
                          key: "@type"
                          value {
                            string_value: "type.googleapis.com/apikeys.ApiKey"
                          }
                        }
                        fields {
                          key: "numResponseItems"
                          value {
                            string_value: "-1"
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          )pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));
}

TEST_F(FilterTestExtractOk, ExtractCardinalityOfZero) {
  setUp(R"pb(
    mode: FIRST_AND_LAST
    extraction_by_method: {
      key: "apikeys.ApiKeys.ListApiKeys"
      value: {
        response_extraction_by_field: { key: "keys" value: EXTRACT_REPEATED_CARDINALITY }
      }
    })pb");

  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/ListApiKeys"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ListApiKeysResponse response;
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
            fields {
              key: "responses"
              value {
                struct_value {
                  fields {
                    key: "first"
                    value {
                      struct_value {
                        fields {
                          key: "@type"
                          value {
                            string_value: "type.googleapis.com/apikeys.ListApiKeysResponse"
                          }
                        }
                        fields {
                          key: "numResponseItems"
                          value {
                            string_value: "0"
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          )pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));
}

TEST_F(FilterTestExtractOk, ExtractCardinalityInteroperative) {
  setUp(R"pb(
    mode: FIRST_AND_LAST
    extraction_by_method: {
      key: "apikeys.ApiKeys.ListApiKeys"
      value: {
        response_extraction_by_field: { key: "keys" value: EXTRACT_REPEATED_CARDINALITY }
        response_extraction_by_field: { key: "next_page_token" value: EXTRACT }
      }
    })pb");

  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/ListApiKeys"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ListApiKeysResponse response;
  response.add_keys();
  response.add_keys();
  response.set_next_page_token("next-page");
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
            fields {
              key: "responses"
              value {
                struct_value {
                  fields {
                    key: "first"
                    value {
                      struct_value {
                        fields {
                          key: "@type"
                          value {
                            string_value: "type.googleapis.com/apikeys.ListApiKeysResponse"
                          }
                        }
                        fields {
                          key: "nextPageToken"
                          value {
                            string_value: "next-page"
                          }
                        }
                        fields {
                          key: "numResponseItems"
                          value {
                            string_value: "2"
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          )pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));
}

TEST_F(FilterTestExtractOk, ExtractCardinalityStreaming) {
  setUp(R"pb(
    mode: FIRST_AND_LAST
    extraction_by_method: {
      key: "apikeys.ApiKeys.CreateApiKeyInStream"
      value: {
        response_extraction_by_field: {
          key: "repeated_string_field"
          value: EXTRACT_REPEATED_CARDINALITY
        }
      }
    })pb");
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKeyInStream"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response1 = makeCreateApiKeyResponse(R"pb(
    name: "apikey-name-1"
    repeated_string_field: "a"
    repeated_string_field: "b"
  )pb");
  Envoy::Buffer::InstancePtr response_data1 = Envoy::Grpc::Common::serializeToGrpcFrame(response1);

  apikeys::ApiKey response2 = makeCreateApiKeyResponse(R"pb(
    name: "apikey-name-2"
    repeated_string_field: "c"
  )pb");
  Envoy::Buffer::InstancePtr response_data2 = Envoy::Grpc::Common::serializeToGrpcFrame(response2);

  Envoy::Buffer::OwnedImpl response_data;
  response_data.move(*response_data1);
  response_data.move(*response_data2);
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(response_data, false));
  checkSerializedData<apikeys::ApiKey>(response_data, {response1, response2});

  apikeys::ApiKey response3 = makeCreateApiKeyResponse(R"pb(
    name: "apikey-name-3"
    repeated_string_field: "d"
    repeated_string_field: "e"
    repeated_string_field: "f"
  )pb");
  Envoy::Buffer::InstancePtr response_data3 = Envoy::Grpc::Common::serializeToGrpcFrame(response3);
  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "numResponseItems"
              value {
                string_value: "2"
              }
            }
          }
        }
      }
      fields {
        key: "last"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "numResponseItems"
              value {
                string_value: "3"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data3, true));
  checkSerializedData<apikeys::ApiKey>(*response_data3, {response3});
}

using FilterTestFieldTypes = FilterTestBase;

TEST_F(FilterTestFieldTypes, SingularType) {
  setUp(R"pb(
mode: FIRST_AND_LAST
extraction_by_method: {
  key: "apikeys.ApiKeys.CreateApiKey"
  value: {
    request_extraction_by_field: {
      key: "supported_types.string"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.uint32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.uint64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.int32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.int64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.sint32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.sint64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.fixed32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.fixed64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.sfixed32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.sfixed64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.float"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "supported_types.double"
      value: EXTRACT
    }
    response_extraction_by_field: {
      key: "kms_key"
      value: EXTRACT
    }
    response_extraction_by_field: {
      key: "location"
      value: EXTRACT
    }
  }
})pb");
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));

  CreateApiKeyRequest request = makeCreateApiKeyRequest(
      R"pb(
supported_types: {
  string: "1"
  uint32: 2
  uint64: 3
  int32: 4
  int64: 5
  sint32: 6
  sint64: 7
  fixed32: 8
  fixed64: 9
  sfixed32: 10
  sfixed64: 11
  float: 1.2
  double: 1.3
}
)pb");
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, "envoy.filters.http.proto_message_extraction");
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "supportedTypes"
              value {
                struct_value {
                  fields {
                    key: "double"
                    value {
                      number_value: 1.3
                    }
                  }
                  fields {
                    key: "fixed32"
                    value {
                      number_value: 8
                    }
                  }
                  fields {
                    key: "fixed64"
                    value {
                      string_value: "9"
                    }
                  }
                  fields {
                    key: "float"
                    value {
                      number_value: 1.2
                    }
                  }
                  fields {
                    key: "int32"
                    value {
                      number_value: 4
                    }
                  }
                  fields {
                    key: "int64"
                    value {
                      string_value: "5"
                    }
                  }
                  fields {
                    key: "sfixed32"
                    value {
                      number_value: 10
                    }
                  }
                  fields {
                    key: "sfixed64"
                    value {
                      string_value: "11"
                    }
                  }
                  fields {
                    key: "sint32"
                    value {
                      number_value: 6
                    }
                  }
                  fields {
                    key: "sint64"
                    value {
                      string_value: "7"
                    }
                  }
                  fields {
                    key: "string"
                    value {
                      string_value: "1"
                    }
                  }
                  fields {
                    key: "uint32"
                    value {
                      number_value: 2
                    }
                  }
                  fields {
                    key: "uint64"
                    value {
                      string_value: "3"
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
})pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "kmsKey"
              value {
                string_value: "projects/my-project/locations/my-location"
              }
            }
            fields {
              key: "location"
              value {
                string_value: "global"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

TEST_F(FilterTestFieldTypes, RepeatedTypes) {
  setUp(R"pb(
mode: FIRST_AND_LAST
extraction_by_method: {
  key: "apikeys.ApiKeys.CreateApiKey"
  value: {
    request_extraction_by_field: {
      key: "repeated_supported_types.string"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.uint32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.uint64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.int32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.int64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.sint32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.sint64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.fixed32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.fixed64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.sfixed32"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.sfixed64"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.float"
      value: EXTRACT
    }
    request_extraction_by_field: {
      key: "repeated_supported_types.double"
      value: EXTRACT
    }
  }
})pb");
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));

  CreateApiKeyRequest request = makeCreateApiKeyRequest(
      R"pb(
repeated_supported_types: {
  string: "1"
  uint32: 2
  uint64: 3
  int32: 4
  int64: 5
  sint32: 6
  sint64: 7
  fixed32: 8
  fixed64: 9
  sfixed32: 10
  sfixed64: 11
  float: 1.2
  double: 1.3
  string: "11"
  uint32: 22
  uint64: 33
  int32: 44
  int64: 55
  sint32: 66
  sint64: 77
  fixed32: 88
  fixed64: 99
  sfixed32: 1010
  sfixed64: 1111
  float: 1.212
  double: 1.313
}

)pb");
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, "envoy.filters.http.proto_message_extraction");
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "repeatedSupportedTypes"
              value {
                struct_value {
                  fields {
                    key: "double"
                    value {
                      list_value {
                        values {
                          number_value: 1.3
                        }
                        values {
                          number_value: 1.313
                        }
                      }
                    }
                  }
                  fields {
                    key: "fixed32"
                    value {
                      list_value {
                        values {
                          number_value: 8
                        }
                        values {
                          number_value: 88
                        }
                      }
                    }
                  }
                  fields {
                    key: "fixed64"
                    value {
                      list_value {
                        values {
                          string_value: "9"
                        }
                        values {
                          string_value: "99"
                        }
                      }
                    }
                  }
                  fields {
                    key: "float"
                    value {
                      list_value {
                        values {
                          number_value: 1.2
                        }
                        values {
                          number_value: 1.212
                        }
                      }
                    }
                  }
                  fields {
                    key: "int32"
                    value {
                      list_value {
                        values {
                          number_value: 4
                        }
                        values {
                          number_value: 44
                        }
                      }
                    }
                  }
                  fields {
                    key: "int64"
                    value {
                      list_value {
                        values {
                          string_value: "5"
                        }
                        values {
                          string_value: "55"
                        }
                      }
                    }
                  }
                  fields {
                    key: "sfixed32"
                    value {
                      list_value {
                        values {
                          number_value: 10
                        }
                        values {
                          number_value: 1010
                        }
                      }
                    }
                  }
                  fields {
                    key: "sfixed64"
                    value {
                      list_value {
                        values {
                          string_value: "11"
                        }
                        values {
                          string_value: "1111"
                        }
                      }
                    }
                  }
                  fields {
                    key: "sint32"
                    value {
                      list_value {
                        values {
                          number_value: 6
                        }
                        values {
                          number_value: 66
                        }
                      }
                    }
                  }
                  fields {
                    key: "sint64"
                    value {
                      list_value {
                        values {
                          string_value: "7"
                        }
                        values {
                          string_value: "77"
                        }
                      }
                    }
                  }
                  fields {
                    key: "string"
                    value {
                      list_value {
                        values {
                          string_value: "1"
                        }
                        values {
                          string_value: "11"
                        }
                      }
                    }
                  }
                  fields {
                    key: "uint32"
                    value {
                      list_value {
                        values {
                          number_value: 2
                        }
                        values {
                          number_value: 22
                        }
                      }
                    }
                  }
                  fields {
                    key: "uint64"
                    value {
                      list_value {
                        values {
                          string_value: "3"
                        }
                        values {
                          string_value: "33"
                        }
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
})pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});
}

using FilterTestWithExtractRedacted = FilterTestBase;

TEST_F(FilterTestWithExtractRedacted, UnarySingleBuffer) {
  setUp(R"pb(
      mode: FIRST_AND_LAST
      extraction_by_method: {
        key: "apikeys.ApiKeys.CreateApiKey"
        value: {
          request_extraction_by_field: { key: "parent" value: EXTRACT_REDACT }
          request_extraction_by_field: { key: "key.name" value: EXTRACT_REDACT }
          request_extraction_by_field: { key: "key.display_name" value: EXTRACT }
          response_extraction_by_field: { key: "expire_time" value: EXTRACT_REDACT }
          response_extraction_by_field: { key: "kms_key" value: EXTRACT }
        }
      }
    )pb");

  Envoy::Http::TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "key"
              value {
                struct_value {
                  fields {
                    key: "displayName"
                    value {
                      string_value: "Display Name"
                    }
                  }
                }
              }
            }
            fields {
              key: "parent"
              value {
                struct_value {
                }
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "expireTime"
              value {
                struct_value {
                }
              }
            }
            fields {
              key: "kmsKey"
              value {
                string_value: "projects/my-project/locations/my-location"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

TEST_F(FilterTestWithExtractRedacted, StreamingMultipleMessageSingleBuffer) {
  setUp(R"pb(
mode: FIRST_AND_LAST
extraction_by_method: {
  key: "apikeys.ApiKeys.CreateApiKeyInStream"
  value: {
    request_extraction_by_field: {
      key: "parent"
      value: EXTRACT_REDACT
    }
    response_extraction_by_field: {
      key: "name"
      value: EXTRACT_REDACT
    }
  }
}
    )pb");
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKeyInStream"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));
  CreateApiKeyRequest request1 = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data1 = Envoy::Grpc::Common::serializeToGrpcFrame(request1);
  CreateApiKeyRequest request2 = makeCreateApiKeyRequest(
      R"pb(
      parent: "from-req2"
)pb");
  Envoy::Buffer::InstancePtr request_data2 = Envoy::Grpc::Common::serializeToGrpcFrame(request2);
  CreateApiKeyRequest request3 = makeCreateApiKeyRequest(
      R"pb(
      parent: "from-req3"
)pb");
  Envoy::Buffer::InstancePtr request_data3 = Envoy::Grpc::Common::serializeToGrpcFrame(request3);

  // Split into multiple buffers.
  Envoy::Buffer::OwnedImpl request_data;
  request_data.move(*request_data1);
  request_data.move(*request_data2);
  request_data.move(*request_data3);
  EXPECT_EQ(request_data1->length(), 0);
  EXPECT_EQ(request_data2->length(), 0);
  EXPECT_EQ(request_data3->length(), 0);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(request_data, false));

  // Inject data back and no data modification.
  checkSerializedData<CreateApiKeyRequest>(request_data, {request1, request2, request3});

  // No op for the following messages.
  CreateApiKeyRequest request4 = makeCreateApiKeyRequest(
      R"pb(
      parent: "from-req4"
)pb");
  Envoy::Buffer::InstancePtr request_data4 = Envoy::Grpc::Common::serializeToGrpcFrame(request4);
  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, "envoy.filters.http.proto_message_extraction");
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "requests"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "parent"
              value {
                struct_value {
                }
              }
            }
          }
        }
      }
      fields {
        key: "last"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.CreateApiKeyRequest"
              }
            }
            fields {
              key: "parent"
              value {
                struct_value {
                }
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data4, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data4, {request4});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, true));

  apikeys::ApiKey response1 = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data1 = Envoy::Grpc::Common::serializeToGrpcFrame(response1);
  apikeys::ApiKey response2 = makeCreateApiKeyResponse(
      R"pb(
  name: "apikey-name-2"
  display_name: "Display Name"
  current_key: "current-key"
  create_time { seconds: 1684306560 nanos: 0 }
  update_time { seconds: 1684306560 nanos: 0 }
  location: "global"
  kms_key: "projects/my-project/locations/my-location"
  expire_time { seconds: 1715842560 nanos: 0 }
)pb");
  Envoy::Buffer::InstancePtr response_data2 = Envoy::Grpc::Common::serializeToGrpcFrame(response2);
  apikeys::ApiKey response3 = makeCreateApiKeyResponse(
      R"pb(
  name: "apikey-name-3"
  display_name: "Display Name"
  current_key: "current-key"
  create_time { seconds: 1684306560 nanos: 0 }
  update_time { seconds: 1684306560 nanos: 0 }
  location: "global"
  kms_key: "projects/my-project/locations/my-location"
  expire_time { seconds: 1715842560 nanos: 0 }
)pb");
  Envoy::Buffer::InstancePtr response_data3 = Envoy::Grpc::Common::serializeToGrpcFrame(response3);

  // Split into multiple buffers.
  Envoy::Buffer::OwnedImpl response_data;
  response_data.move(*response_data1);
  response_data.move(*response_data2);
  response_data.move(*response_data3);
  EXPECT_EQ(response_data1->length(), 0);
  EXPECT_EQ(response_data2->length(), 0);
  EXPECT_EQ(response_data3->length(), 0);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(response_data, false));

  // Inject data back and no data modification.
  checkSerializedData<apikeys::ApiKey>(response_data, {response1, response2, response3});

  apikeys::ApiKey response4 = makeCreateApiKeyResponse(
      R"pb(
  name: "last-apikey-name"
  display_name: "Display Name"
  current_key: "current-key"
  create_time { seconds: 1684306560 nanos: 0 }
  update_time { seconds: 1684306560 nanos: 0 }
  location: "global"
  kms_key: "projects/my-project/locations/my-location"
  expire_time { seconds: 1715842560 nanos: 0 }
)pb");
  Envoy::Buffer::InstancePtr response_data4 = Envoy::Grpc::Common::serializeToGrpcFrame(response4);
  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, "envoy.filters.http.proto_message_extraction");
        checkProtoStruct(new_dynamic_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "name"
              value {
                struct_value {
                }
              }
            }
          }
        }
      }
      fields {
        key: "last"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "name"
              value {
                struct_value {
                }
              }
            }
          }
        }
      }
    }
  }
}
)pb");
      });
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data4, true));
  checkSerializedData<apikeys::ApiKey>(*response_data4, {response4});
}

using FilterTestExtractRejected = FilterTestBase;

TEST_F(FilterTestExtractRejected, BufferLimitedExceeded) {
  setUp();
  ON_CALL(mock_decoder_callbacks_, bufferLimit()).WillByDefault(testing::Return(0));

  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_,
              sendLocalReply(
                  Http::Code::BadRequest, "Rejected because internal buffer limits are exceeded.",
                  Eq(nullptr), Eq(Envoy::Grpc::Status::FailedPrecondition),
                  "proto_message_extraction_FAILED_PRECONDITION{REQUEST_BUFFER_CONVERSION_FAIL}"));
  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer,
            filter_->decodeData(*request_data, true));

  ON_CALL(mock_encoder_callbacks_, bufferLimit()).WillByDefault(testing::Return(0));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, true));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_,
              sendLocalReply(
                  Http::Code::BadRequest, "Rejected because internal buffer limits are exceeded.",
                  Eq(nullptr), Eq(Envoy::Grpc::Status::FailedPrecondition),
                  "proto_message_extraction_FAILED_PRECONDITION{RESPONSE_BUFFER_CONVERSION_FAIL}"));
  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer,
            filter_->encodeData(*response_data, true));
}

TEST_F(FilterTestExtractRejected, NotEnoughData) {
  setUp();
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, false));

  Envoy::Buffer::OwnedImpl empty;

  EXPECT_CALL(mock_decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "did not receive enough data to form a message.", Eq(nullptr),
                             Eq(Envoy::Grpc::Status::InvalidArgument),
                             "proto_message_extraction_INVALID_ARGUMENT{REQUEST_OUT_OF_DATA}"));
  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(empty, true));

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  EXPECT_CALL(mock_encoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "did not receive enough data to form a message.", Eq(nullptr),
                             Eq(Envoy::Grpc::Status::InvalidArgument),
                             "proto_message_extraction_INVALID_ARGUMENT{RESPONSE_OUT_OF_DATA}"));
  EXPECT_EQ(Envoy::Http::FilterDataStatus::StopIterationNoBuffer, filter_->encodeData(empty, true));
}

TEST_F(FilterTestExtractRejected, RequestMisformedGrpcPath) {
  setUp();
  ON_CALL(mock_decoder_callbacks_, bufferLimit()).WillByDefault(testing::Return(0));

  TestRequestHeaderMapImpl req_headers = TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/misformatted"}, {"content-type", "application/grpc"}};
  EXPECT_CALL(mock_decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             ":path `/misformatted` should be in form of `/package.service/method`",
                             Eq(nullptr), Eq(Envoy::Grpc::Status::InvalidArgument),
                             "proto_message_extraction_INVALID_ARGUMENT{BAD_REQUEST}"));

  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::StopIteration,
            filter_->decodeHeaders(req_headers, false));
}

using FilterTestPassThrough = FilterTestBase;

TEST_F(FilterTestPassThrough, RequestNotGrpc) {
  setUp();
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "not-grpc"}};

  // Pass through headers directly.
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));
}

TEST_F(FilterTestPassThrough, ResponseNotGrpc) {
  setUp();
  Envoy::Http::TestResponseHeaderMapImpl resp_headers =
      TestResponseHeaderMapImpl{{":status", "200"}, {"content-type", "application/grpc"}};

  // Pass through headers directly.
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->encodeHeaders(resp_headers, true));
}

TEST_F(FilterTestPassThrough, PathNotExist) {
  setUp();
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"}, {"content-type", "application/grpc"}};

  // Pass through headers directly.
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));
}

TEST_F(FilterTestPassThrough, UnconfiguredRequest) {
  setUp();
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/pkg.svc/UnconfiguredRequest"},
                               {"content-type", "application/grpc"}};

  // Pass through headers directly.
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));
}

TEST_F(FilterTestPassThrough, NothingToExtract) {
  setUp(R"pb(
mode: FIRST_AND_LAST
extraction_by_method: {
  key: "apikeys.ApiKeys.CreateApiKeyInStream"
  value: {}
}
    )pb");
  TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest("");
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse("");
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

using FilterTestWithExtractModeUnspecified = FilterTestBase;

TEST_F(FilterTestWithExtractModeUnspecified, ModeUnspecified) {
  // Mode unspecified is treated as FIRST_AND_LAST.
  setUp(R"pb(
      mode: ExtractMode_UNSPECIFIED
      extraction_by_method: {
        key: "apikeys.ApiKeys.CreateApiKey"
        value: {
          request_extraction_by_field: { key: "parent" value: EXTRACT }
          response_extraction_by_field: { key: "name" value: EXTRACT }
        }
      }
    )pb");

  Envoy::Http::TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedRequestExtractedResult);
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedResponseExtractedResult);
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

// ExtractDirective_UNSPECIFIED is treated as EXTRACT.
using FilterTestWithExtractDirectiveUnspecified = FilterTestBase;

TEST_F(FilterTestWithExtractDirectiveUnspecified, HappyPath) {
  setUp(R"pb(
      mode: FIRST_AND_LAST
      extraction_by_method: {
        key: "apikeys.ApiKeys.CreateApiKey"
        value: {
          request_extraction_by_field: { key: "parent" value: ExtractDirective_UNSPECIFIED }
          response_extraction_by_field: { key: "name" value: ExtractDirective_UNSPECIFIED }
        }
      }
    )pb");

  Envoy::Http::TestRequestHeaderMapImpl req_headers =
      TestRequestHeaderMapImpl{{":method", "POST"},
                               {":path", "/apikeys.ApiKeys/CreateApiKey"},
                               {"content-type", "application/grpc"}};
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(req_headers, true));

  CreateApiKeyRequest request = makeCreateApiKeyRequest();
  Envoy::Buffer::InstancePtr request_data = Envoy::Grpc::Common::serializeToGrpcFrame(request);

  EXPECT_CALL(mock_decoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedRequestExtractedResult);
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->decodeData(*request_data, true));

  // No data modification.
  checkSerializedData<CreateApiKeyRequest>(*request_data, {request});

  Envoy::Http::TestResponseHeaderMapImpl resp_headers = TestResponseHeaderMapImpl{
      {":status", "200"},
      {"grpc-status", "1"},
      {"content-type", "application/grpc"},
  };
  EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue,
            filter_->encodeHeaders(resp_headers, false));

  apikeys::ApiKey response = makeCreateApiKeyResponse();
  Envoy::Buffer::InstancePtr response_data = Envoy::Grpc::Common::serializeToGrpcFrame(response);

  EXPECT_CALL(mock_encoder_callbacks_.stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](const std::string& ns, const Envoy::Protobuf::Struct& new_dynamic_metadata) {
        EXPECT_EQ(ns, kFilterName);
        checkProtoStruct(new_dynamic_metadata, kExpectedResponseExtractedResult);
      });

  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter_->encodeData(*response_data, true));

  // No data modification.
  checkSerializedData<apikeys::ApiKey>(*response_data, {response});
}

// The callbacks of one stream, recording the dynamic metadata that the filter sets.
struct StreamCallbacks {
  StreamCallbacks() {
    ON_CALL(decoder, bufferLimit()).WillByDefault(testing::Return(UINT32_MAX));
    ON_CALL(encoder, bufferLimit()).WillByDefault(testing::Return(UINT32_MAX));
    ON_CALL(decoder.stream_info_, setDynamicMetadata(_, _))
        .WillByDefault([this](const std::string&, const Envoy::Protobuf::Struct& metadata) {
          request_metadata = metadata;
        });
    ON_CALL(encoder.stream_info_, setDynamicMetadata(_, _))
        .WillByDefault([this](const std::string&, const Envoy::Protobuf::Struct& metadata) {
          response_metadata = metadata;
        });
  }

  testing::NiceMock<MockStreamDecoderFilterCallbacks> decoder;
  testing::NiceMock<MockStreamEncoderFilterCallbacks> encoder;
  Envoy::Protobuf::Struct request_metadata;
  Envoy::Protobuf::Struct response_metadata;
};

// Returns `metadata[category][position][field]` as a string, or "" if it isn't there.
std::string extractedValue(const Envoy::Protobuf::Struct& metadata, const std::string& category,
                           const std::string& position, const std::string& field) {
  const auto category_it = metadata.fields().find(category);
  if (category_it == metadata.fields().end()) {
    return "";
  }
  const auto& positions = category_it->second.struct_value().fields();
  const auto position_it = positions.find(position);
  if (position_it == positions.end()) {
    return "";
  }
  const auto& fields = position_it->second.struct_value().fields();
  const auto field_it = fields.find(field);
  return field_it == fields.end() ? "" : field_it->second.string_value();
}

// The extractor of a gRPC method is created once per FilterConfig and shared by every stream of the
// method, on every worker thread. These tests run several streams against one FilterConfig and
// check that each stream's dynamic metadata only holds its own messages.
class FilterTestStreamIsolation : public FilterTestBase {
protected:
  std::unique_ptr<Filter> makeFilter(StreamCallbacks& callbacks) {
    auto filter = std::make_unique<Filter>(*filter_config_);
    filter->setDecoderFilterCallbacks(callbacks.decoder);
    filter->setEncoderFilterCallbacks(callbacks.encoder);
    return filter;
  }

  static void sendRequestHeaders(Filter& filter, const std::string& path) {
    TestRequestHeaderMapImpl headers{
        {":method", "POST"}, {":path", path}, {"content-type", "application/grpc"}};
    EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter.decodeHeaders(headers, false));
  }

  static void sendRequestMessage(Filter& filter, const CreateApiKeyRequest& request,
                                 bool end_stream) {
    Envoy::Buffer::InstancePtr data = Envoy::Grpc::Common::serializeToGrpcFrame(request);
    EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter.decodeData(*data, end_stream));
  }

  static void sendResponseHeaders(Filter& filter) {
    TestResponseHeaderMapImpl headers{{":status", "200"}, {"content-type", "application/grpc"}};
    EXPECT_EQ(Envoy::Http::FilterHeadersStatus::Continue, filter.encodeHeaders(headers, false));
  }

  static void sendResponseMessage(Filter& filter, const ApiKey& response, bool end_stream) {
    Envoy::Buffer::InstancePtr data = Envoy::Grpc::Common::serializeToGrpcFrame(response);
    EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, filter.encodeData(*data, end_stream));
  }

  static void sendResponse(Filter& filter, const ApiKey& response) {
    sendResponseHeaders(filter);
    sendResponseMessage(filter, response, true);
  }

  static constexpr absl::string_view kStreamingConfig = R"pb(
mode: FIRST_AND_LAST
extraction_by_method: {
  key: "apikeys.ApiKeys.CreateApiKeyInStream"
  value: {
    request_extraction_by_field: {
      key: "parent"
      value: EXTRACT
    }
    response_extraction_by_field: {
      key: "name"
      value: EXTRACT
    }
  }
}
    )pb";
};

// Two unary calls of the same method on one worker thread, both requests before either response,
// as on a multiplexed HTTP/2 connection.
TEST_F(FilterTestStreamIsolation, InterleavedUnaryStreamsKeepTheirOwnResponseMetadata) {
  setUp();
  StreamCallbacks callbacks_a;
  StreamCallbacks callbacks_b;
  std::unique_ptr<Filter> stream_a = makeFilter(callbacks_a);
  std::unique_ptr<Filter> stream_b = makeFilter(callbacks_b);

  sendRequestHeaders(*stream_a, "/apikeys.ApiKeys/CreateApiKey");
  sendRequestMessage(*stream_a, makeCreateApiKeyRequest(R"pb(parent: "project-a")pb"), true);
  sendRequestHeaders(*stream_b, "/apikeys.ApiKeys/CreateApiKey");
  sendRequestMessage(*stream_b, makeCreateApiKeyRequest(R"pb(parent: "project-b")pb"), true);
  sendResponse(*stream_a, makeCreateApiKeyResponse(R"pb(name: "key-of-a")pb"));
  sendResponse(*stream_b, makeCreateApiKeyResponse(R"pb(name: "key-of-b")pb"));

  EXPECT_EQ(extractedValue(callbacks_a.request_metadata, "requests", "first", "parent"),
            "project-a");
  EXPECT_EQ(extractedValue(callbacks_b.request_metadata, "requests", "first", "parent"),
            "project-b");
  EXPECT_EQ(extractedValue(callbacks_a.response_metadata, "responses", "first", "name"),
            "key-of-a");
  EXPECT_EQ(extractedValue(callbacks_b.response_metadata, "responses", "first", "name"),
            "key-of-b");
  checkProtoStruct(callbacks_b.response_metadata, R"pb(
fields {
  key: "responses"
  value {
    struct_value {
      fields {
        key: "first"
        value {
          struct_value {
            fields {
              key: "@type"
              value {
                string_value: "type.googleapis.com/apikeys.ApiKey"
              }
            }
            fields {
              key: "name"
              value {
                string_value: "key-of-b"
              }
            }
          }
        }
      }
    }
  }
}
)pb");
}

// Two client-streaming calls of the same method on one worker thread, with their request messages
// interleaved.
TEST_F(FilterTestStreamIsolation, InterleavedStreamingRequestsKeepTheirOwnRequestMetadata) {
  setUp(kStreamingConfig);
  StreamCallbacks callbacks_a;
  StreamCallbacks callbacks_b;
  std::unique_ptr<Filter> stream_a = makeFilter(callbacks_a);
  std::unique_ptr<Filter> stream_b = makeFilter(callbacks_b);

  sendRequestHeaders(*stream_a, "/apikeys.ApiKeys/CreateApiKeyInStream");
  sendRequestMessage(*stream_a, makeCreateApiKeyRequest(R"pb(parent: "a-1")pb"), false);
  sendRequestHeaders(*stream_b, "/apikeys.ApiKeys/CreateApiKeyInStream");
  sendRequestMessage(*stream_b, makeCreateApiKeyRequest(R"pb(parent: "b-1")pb"), false);
  sendRequestMessage(*stream_a, makeCreateApiKeyRequest(R"pb(parent: "a-2")pb"), true);
  sendRequestMessage(*stream_b, makeCreateApiKeyRequest(R"pb(parent: "b-2")pb"), true);

  EXPECT_EQ(extractedValue(callbacks_a.request_metadata, "requests", "first", "parent"), "a-1");
  EXPECT_EQ(extractedValue(callbacks_a.request_metadata, "requests", "last", "parent"), "a-2");
  EXPECT_EQ(extractedValue(callbacks_b.request_metadata, "requests", "first", "parent"), "b-1");
  EXPECT_EQ(extractedValue(callbacks_b.request_metadata, "requests", "last", "parent"), "b-2");
}

// Two server-streaming calls of the same method on one worker thread, with their response messages
// interleaved.
TEST_F(FilterTestStreamIsolation, InterleavedStreamingResponsesKeepTheirOwnResponseMetadata) {
  setUp(kStreamingConfig);
  StreamCallbacks callbacks_a;
  StreamCallbacks callbacks_b;
  std::unique_ptr<Filter> stream_a = makeFilter(callbacks_a);
  std::unique_ptr<Filter> stream_b = makeFilter(callbacks_b);

  sendRequestHeaders(*stream_a, "/apikeys.ApiKeys/CreateApiKeyInStream");
  sendRequestMessage(*stream_a, makeCreateApiKeyRequest(R"pb(parent: "project-a")pb"), true);
  sendRequestHeaders(*stream_b, "/apikeys.ApiKeys/CreateApiKeyInStream");
  sendRequestMessage(*stream_b, makeCreateApiKeyRequest(R"pb(parent: "project-b")pb"), true);

  sendResponseHeaders(*stream_a);
  sendResponseMessage(*stream_a, makeCreateApiKeyResponse(R"pb(name: "a-1")pb"), false);
  sendResponseHeaders(*stream_b);
  sendResponseMessage(*stream_b, makeCreateApiKeyResponse(R"pb(name: "b-1")pb"), false);
  sendResponseMessage(*stream_a, makeCreateApiKeyResponse(R"pb(name: "a-2")pb"), true);
  sendResponseMessage(*stream_b, makeCreateApiKeyResponse(R"pb(name: "b-2")pb"), true);

  EXPECT_EQ(extractedValue(callbacks_a.response_metadata, "responses", "first", "name"), "a-1");
  EXPECT_EQ(extractedValue(callbacks_a.response_metadata, "responses", "last", "name"), "a-2");
  EXPECT_EQ(extractedValue(callbacks_b.response_metadata, "responses", "first", "name"), "b-1");
  EXPECT_EQ(extractedValue(callbacks_b.response_metadata, "responses", "last", "name"), "b-2");
}

// All the messages of a direction arrive in one buffer that also ends it, so the first message has
// to be kept until the last one is processed.
TEST_F(FilterTestStreamIsolation, MessagesInOneFinalBufferSetFirstAndLast) {
  setUp(kStreamingConfig);
  StreamCallbacks callbacks;
  std::unique_ptr<Filter> stream = makeFilter(callbacks);

  sendRequestHeaders(*stream, "/apikeys.ApiKeys/CreateApiKeyInStream");
  Envoy::Buffer::OwnedImpl request_data;
  for (absl::string_view pb :
       {R"pb(parent: "p-1")pb", R"pb(parent: "p-2")pb", R"pb(parent: "p-3")pb"}) {
    request_data.move(*Envoy::Grpc::Common::serializeToGrpcFrame(makeCreateApiKeyRequest(pb)));
  }
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, stream->decodeData(request_data, true));

  sendResponseHeaders(*stream);
  Envoy::Buffer::OwnedImpl response_data;
  for (absl::string_view pb : {R"pb(name: "n-1")pb", R"pb(name: "n-2")pb", R"pb(name: "n-3")pb"}) {
    response_data.move(*Envoy::Grpc::Common::serializeToGrpcFrame(makeCreateApiKeyResponse(pb)));
  }
  EXPECT_EQ(Envoy::Http::FilterDataStatus::Continue, stream->encodeData(response_data, true));

  EXPECT_EQ(extractedValue(callbacks.request_metadata, "requests", "first", "parent"), "p-1");
  EXPECT_EQ(extractedValue(callbacks.request_metadata, "requests", "last", "parent"), "p-3");
  EXPECT_EQ(extractedValue(callbacks.response_metadata, "responses", "first", "name"), "n-1");
  EXPECT_EQ(extractedValue(callbacks.response_metadata, "responses", "last", "name"), "n-3");
}

// Unary calls of the same method on several threads at once, as on Envoy's worker threads, which
// share the FilterConfig.
TEST_F(FilterTestStreamIsolation, StreamsOnConcurrentThreadsKeepTheirOwnMetadata) {
  setUp();
  constexpr int kThreads = 4;
  constexpr int kStreamsPerThread = 2000;
  std::atomic<int> streams_with_foreign_metadata{0};

  // Runs unary calls one after another on the calling thread and counts the streams whose
  // metadata isn't exactly their own single request and response.
  auto run_streams = [this, &streams_with_foreign_metadata](int t) {
    const std::string parent = absl::StrCat("project-", t);
    const std::string name = absl::StrCat("key-", t);
    const CreateApiKeyRequest request =
        makeCreateApiKeyRequest(absl::StrCat("parent: \"", parent, "\""));
    const ApiKey response = makeCreateApiKeyResponse(absl::StrCat("name: \"", name, "\""));
    StreamCallbacks callbacks;
    for (int i = 0; i < kStreamsPerThread; ++i) {
      callbacks.request_metadata.Clear();
      callbacks.response_metadata.Clear();
      std::unique_ptr<Filter> filter = makeFilter(callbacks);
      sendRequestHeaders(*filter, "/apikeys.ApiKeys/CreateApiKey");
      sendRequestMessage(*filter, request, true);
      sendResponse(*filter, response);

      const Envoy::Protobuf::Struct& req = callbacks.request_metadata;
      const Envoy::Protobuf::Struct& resp = callbacks.response_metadata;
      if (extractedValue(req, "requests", "first", "parent") != parent ||
          !extractedValue(req, "requests", "last", "parent").empty() ||
          extractedValue(resp, "responses", "first", "name") != name ||
          !extractedValue(resp, "responses", "last", "name").empty()) {
        ++streams_with_foreign_metadata;
      }
    }
  };

  std::vector<Envoy::Thread::ThreadPtr> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.push_back(api_->threadFactory().createThread([&run_streams, t]() { run_streams(t); }));
  }
  for (Envoy::Thread::ThreadPtr& thread : threads) {
    thread->join();
  }

  EXPECT_EQ(streams_with_foreign_metadata.load(), 0);
}

} // namespace

} // namespace ProtoMessageExtraction
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
