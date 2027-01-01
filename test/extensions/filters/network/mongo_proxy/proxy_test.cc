#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "envoy/extensions/filters/common/fault/v3/fault.pb.h"
#include "envoy/stats/stats.h"
#include "envoy/type/v3/percent.pb.h"

#include "source/extensions/filters/network/mongo_proxy/bson_impl.h"
#include "source/extensions/filters/network/mongo_proxy/codec_impl.h"
#include "source/extensions/filters/network/mongo_proxy/mongo_stats.h"
#include "source/extensions/filters/network/mongo_proxy/proxy.h"
#include "source/extensions/filters/network/well_known_names.h"

#include "test/common/stream_info/test_util.h"
#include "test/mocks/access_log/mocks.h"
#include "test/mocks/common.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/printers.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::AtLeast;
using testing::Contains;
using testing::ElementsAre;
using testing::HasSubstr;
using testing::IsEmpty;
using testing::Key;
using testing::Matcher;
using testing::NiceMock;
using testing::Property;
using testing::Return;
using testing::ReturnRef;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace MongoProxy {

class MockDecoder : public Decoder {
public:
  MOCK_METHOD(void, onData, (Buffer::Instance & data));
};

class TestProxyFilter : public ProxyFilter {
public:
  using ProxyFilter::ProxyFilter;

  // ProxyFilter
  DecoderPtr createDecoder(DecoderCallbacks& callbacks) override {
    callbacks_ = &callbacks;
    return DecoderPtr{decoder_};
  }

  MockDecoder* decoder_{new MockDecoder()};
  DecoderCallbacks* callbacks_{};
};

class MongoProxyFilterTest : public testing::Test {
public:
  MongoProxyFilterTest()
      : mongo_stats_(std::make_shared<MongoStats>(*store_.rootScope(), "test",
                                                  std::vector<std::string>{"insert", "count"})),
        stream_info_(time_source_) {
    setup();
  }

  void setup() {
    ON_CALL(runtime_.snapshot_, featureEnabled("mongo.proxy_enabled", 100))
        .WillByDefault(Return(true));
    ON_CALL(runtime_.snapshot_, featureEnabled("mongo.connection_logging_enabled", 100))
        .WillByDefault(Return(true));
    ON_CALL(runtime_.snapshot_, featureEnabled("mongo.logging_enabled", 100))
        .WillByDefault(Return(true));

    EXPECT_CALL(read_filter_callbacks_, connection())
        .WillRepeatedly(ReturnRef(read_filter_callbacks_.connection_));
    EXPECT_CALL(read_filter_callbacks_.connection_, streamInfo())
        .WillRepeatedly(ReturnRef(stream_info_));

    EXPECT_CALL(log_manager_, createAccessLog(_)).WillOnce(Return(file_));
    access_log_ = std::make_shared<AccessLog>("test", log_manager_, dispatcher_.timeSource());
  }

  void initializeFilter(bool emit_dynamic_metadata = false) {
    filter_ = std::make_unique<TestProxyFilter>(
        runtime_, access_log_, fault_config_, drain_decision_, server_context_,
        dispatcher_.timeSource(), emit_dynamic_metadata, mongo_stats_, 100);
    filter_->initializeReadFilterCallbacks(read_filter_callbacks_);
    filter_->onNewConnection();

    // NOP currently.
    filter_->onAboveWriteBufferHighWatermark();
    filter_->onBelowWriteBufferLowWatermark();
  }

  void setupDelayFault(bool enable_fault) {
    envoy::extensions::filters::common::fault::v3::FaultDelay fault;
    fault.mutable_percentage()->set_numerator(50);
    fault.mutable_percentage()->set_denominator(envoy::type::v3::FractionalPercent::HUNDRED);
    fault.mutable_fixed_delay()->CopyFrom(Protobuf::util::TimeUtil::MillisecondsToDuration(10));

    fault_config_ = std::make_shared<Filters::Common::Fault::FaultDelayConfig>(fault);

    EXPECT_CALL(
        runtime_.snapshot_,
        featureEnabled("mongo.fault.fixed_delay.percent",
                       testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(50))))
        .WillOnce(Return(enable_fault));

    if (enable_fault) {
      EXPECT_CALL(runtime_.snapshot_, getInteger("mongo.fault.fixed_delay.duration_ms", 10))
          .WillOnce(Return(10));
    }
  }

  Buffer::OwnedImpl fake_data_;
  NiceMock<Stats::MockIsolatedStatsStore> store_;
  MongoStatsSharedPtr mongo_stats_;
  NiceMock<Runtime::MockLoader> runtime_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  std::shared_ptr<Envoy::AccessLog::MockAccessLogFile> file_{
      new NiceMock<Envoy::AccessLog::MockAccessLogFile>()};
  AccessLogSharedPtr access_log_;
  Filters::Common::Fault::FaultDelayConfigSharedPtr fault_config_;
  std::unique_ptr<TestProxyFilter> filter_;
  NiceMock<Network::MockReadFilterCallbacks> read_filter_callbacks_;
  Envoy::AccessLog::MockAccessLogManager log_manager_;
  NiceMock<Network::MockDrainDecision> drain_decision_;
  NiceMock<Server::Configuration::MockServerFactoryContext> server_context_;
  NiceMock<MockTimeSystem> time_source_;
  TestStreamInfo stream_info_;
};

TEST_F(MongoProxyFilterTest, DelayFaults) {
  setupDelayFault(true);
  initializeFilter();

  Event::MockTimer* delay_timer =
      new Event::MockTimer(&read_filter_callbacks_.connection_.dispatcher_);
  EXPECT_CALL(*delay_timer, enableTimer(std::chrono::milliseconds(10), _));
  EXPECT_CALL(*file_, write(_)).Times(AtLeast(1));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });

  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(fake_data_, false));
  EXPECT_EQ(1U, store_.counter("mongo.test.op_query").value());

  // Requests during active delay.
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });

  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(fake_data_, false));
  EXPECT_EQ(2U, store_.counter("mongo.test.op_query").value());

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    GetMoreMessagePtr message(new GetMoreMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->cursorId(1);
    filter_->callbacks_->decodeGetMore(std::move(message));
  });
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(fake_data_, false));
  EXPECT_EQ(1U, store_.counter("mongo.test.op_get_more").value());

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    KillCursorsMessagePtr message(new KillCursorsMessageImpl(0, 0));
    message->numberOfCursorIds(1);
    message->cursorIds({1});
    filter_->callbacks_->decodeKillCursors(std::move(message));
  });
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(fake_data_, false));
  EXPECT_EQ(1U, store_.counter("mongo.test.op_kill_cursors").value());

  EXPECT_CALL(read_filter_callbacks_, continueReading());
  delay_timer->invokeCallback();
  EXPECT_EQ(1U, store_.counter("mongo.test.delays_injected").value());
}

TEST_F(MongoProxyFilterTest, DelayFaultsRuntimeDisabled) {
  setupDelayFault(false);
  initializeFilter();

  EXPECT_CALL(dispatcher_, createTimer_(_)).Times(0);
  EXPECT_CALL(*file_, write(_)).Times(AtLeast(1));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });

  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onData(fake_data_, false));
  EXPECT_EQ(0U, store_.counter("mongo.test.delays_injected").value());
}

TEST_F(MongoProxyFilterTest, DynamicMetadata) {
  initializeFilter(true);

  EXPECT_CALL(*file_, write(_)).Times(AtLeast(1));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  auto& metadata =
      stream_info_.dynamicMetadata().filter_metadata().at(NetworkFilterNames::get().MongoProxy);
  EXPECT_THAT(metadata.fields(), UnorderedElementsAre(IsStructList(
                                     "db.test", ElementsAre(IsStructValueString("query")))));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    InsertMessagePtr message(new InsertMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->documents().push_back(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeInsert(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_THAT(metadata.fields(), UnorderedElementsAre(IsStructList(
                                     "db.test", ElementsAre(IsStructValueString("insert")))));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message1(new QueryMessageImpl(0, 0));
    message1->fullCollectionName("db1.test1");
    message1->flags(0b1110010);
    message1->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message1));

    InsertMessagePtr message2(new InsertMessageImpl(0, 0));
    message2->fullCollectionName("db2.test2");
    message2->documents().push_back(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeInsert(std::move(message2));
  });
  filter_->onData(fake_data_, false);

  EXPECT_THAT(
      metadata.fields(),
      UnorderedElementsAre(IsStructList("db1.test1", ElementsAre(IsStructValueString("query"))),
                           IsStructList("db2.test2", ElementsAre(IsStructValueString("insert")))));
}

TEST_F(MongoProxyFilterTest, Msg) {
  initializeFilter(true);

  EXPECT_CALL(*file_, write(HasSubstr("\"insert\": \"test\"")));
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    MsgMessagePtr message(new MsgMessageImpl(1, 0));
    message->body(
        Bson::DocumentImpl::create()->addString("insert", "test")->addString("$db", "db"));
    message->documentSequences().push_back({"documents", {Bson::DocumentImpl::create()}});
    filter_->callbacks_->decodeMsg(std::move(message));
  });
  filter_->onData(fake_data_, false);

  auto& metadata =
      stream_info_.dynamicMetadata().filter_metadata().at(NetworkFilterNames::get().MongoProxy);
  EXPECT_THAT(metadata.fields(), UnorderedElementsAre(IsStructList(
                                     "db.test", ElementsAre(IsStructValueString("insert")))));
  EXPECT_EQ(1U, store_.counter("mongo.test.op_msg").value());

  EXPECT_CALL(*file_, write(HasSubstr("\"insert\": \"test1\"")));
  EXPECT_CALL(*file_, write(HasSubstr("\"findAndModify\": \"test2\"")));
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    MsgMessagePtr message1(new MsgMessageImpl(2, 0));
    message1->body(
        Bson::DocumentImpl::create()->addString("insert", "test1")->addString("$db", "db"));
    filter_->callbacks_->decodeMsg(std::move(message1));

    MsgMessagePtr message2(new MsgMessageImpl(3, 0));
    message2->body(
        Bson::DocumentImpl::create()->addString("findAndModify", "test2")->addString("$db", "db"));
    filter_->callbacks_->decodeMsg(std::move(message2));
  });
  filter_->onData(fake_data_, false);

  EXPECT_THAT(
      metadata.fields(),
      UnorderedElementsAre(IsStructList("db.test1", ElementsAre(IsStructValueString("insert"))),
                           IsStructList("db.test2", ElementsAre(IsStructValueString("query"),
                                                                IsStructValueString("update")))));

  // A reply has no operations and is only summarized in the log.
  EXPECT_CALL(*file_, write(HasSubstr("\"body\": 1,")));
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    MsgMessagePtr message(new MsgMessageImpl(4, 3));
    message->body(Bson::DocumentImpl::create()->addDouble("ok", 1));
    filter_->callbacks_->decodeMsg(std::move(message));
  });
  filter_->onWrite(fake_data_, false);

  EXPECT_THAT(metadata.fields(), IsEmpty());
  EXPECT_EQ(4U, store_.counter("mongo.test.op_msg").value());
  EXPECT_EQ(0U, store_.counter("mongo.test.decoding_error").value());
}

TEST_F(MongoProxyFilterTest, MsgDelayFaults) {
  setupDelayFault(true);
  initializeFilter();

  // A reply is not delayed.
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    MsgMessagePtr message(new MsgMessageImpl(1, 0));
    message->body(Bson::DocumentImpl::create()->addDouble("ok", 1));
    filter_->callbacks_->decodeMsg(std::move(message));
  });
  EXPECT_EQ(Network::FilterStatus::Continue, filter_->onWrite(fake_data_, false));

  Event::MockTimer* delay_timer =
      new Event::MockTimer(&read_filter_callbacks_.connection_.dispatcher_);
  EXPECT_CALL(*delay_timer, enableTimer(std::chrono::milliseconds(10), _));
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    MsgMessagePtr message(new MsgMessageImpl(2, 0));
    message->body(Bson::DocumentImpl::create()->addInt32("ping", 1)->addString("$db", "admin"));
    filter_->callbacks_->decodeMsg(std::move(message));
  });
  EXPECT_EQ(Network::FilterStatus::StopIteration, filter_->onData(fake_data_, false));

  EXPECT_CALL(read_filter_callbacks_, continueReading());
  delay_timer->invokeCallback();
  EXPECT_EQ(1U, store_.counter("mongo.test.delays_injected").value());
}

TEST_F(MongoProxyFilterTest, DynamicMetadataDisabled) {
  initializeFilter(false);

  EXPECT_CALL(*file_, write(_)).Times(AtLeast(1));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_EQ(0, stream_info_.dynamicMetadata().filter_metadata().count(
                   NetworkFilterNames::get().MongoProxy));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    InsertMessagePtr message(new InsertMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->documents().push_back(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeInsert(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_EQ(0, stream_info_.dynamicMetadata().filter_metadata().count(
                   NetworkFilterNames::get().MongoProxy));
}

TEST_F(MongoProxyFilterTest, Stats) {
  initializeFilter();

  EXPECT_CALL(*file_, write(_)).Times(AtLeast(1));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(
      store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "mongo.test.collection.test.query.reply_num_docs"), 1));
  EXPECT_CALL(
      store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "mongo.test.collection.test.query.reply_size"), 22));
  EXPECT_CALL(
      store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "mongo.test.collection.test.query.reply_time_ms"), _));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    ReplyMessagePtr message(new ReplyMessageImpl(0, 0));
    message->flags(0b11);
    message->cursorId(1);
    message->documents().push_back(Bson::DocumentImpl::create()->addString("hello", "world"));
    filter_->callbacks_->decodeReply(std::move(message));
  });
  filter_->onWrite(fake_data_, false);

  EXPECT_EQ(1U, store_.counter("mongo.test.op_query").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_query_tailable_cursor").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_query_no_cursor_timeout").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_query_await_data").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_query_exhaust").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_query_no_max_time").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_query_scatter_get").value());

  EXPECT_EQ(1U, store_.counter("mongo.test.collection.test.query.total").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.collection.test.query.scatter_get").value());

  EXPECT_EQ(1U, store_.counter("mongo.test.op_reply").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_reply_cursor_not_found").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_reply_query_failure").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_reply_valid_cursor").value());

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    GetMoreMessagePtr message(new GetMoreMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->cursorId(1);
    filter_->callbacks_->decodeGetMore(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    InsertMessagePtr message(new InsertMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->documents().push_back(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeInsert(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    KillCursorsMessagePtr message(new KillCursorsMessageImpl(0, 0));
    message->numberOfCursorIds(1);
    message->cursorIds({1});
    filter_->callbacks_->decodeKillCursors(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    CommandMessagePtr message(new CommandMessageImpl(0, 0));
    message->database(std::string("Test database"));
    message->commandName(std::string("Test command name"));
    message->metadata(Bson::DocumentImpl::create());
    message->commandArgs(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeCommand(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    CommandReplyMessagePtr message(new CommandReplyMessageImpl(0, 0));
    message->metadata(Bson::DocumentImpl::create());
    message->commandReply(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeCommandReply(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_EQ(1U, store_.counter("mongo.test.op_get_more").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_insert").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_kill_cursors").value());
  EXPECT_EQ(0U, store_.counter("mongo.test.delays_injected").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_command").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.op_command_reply").value());
}

TEST_F(MongoProxyFilterTest, CommandStats) {
  initializeFilter();

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.$cmd");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addString("insert", "bar"));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "mongo.test.cmd.insert.reply_num_docs"), 1));
  EXPECT_CALL(store_, deliverHistogramToSinks(
                          Property(&Stats::Metric::name, "mongo.test.cmd.insert.reply_size"), 22));
  EXPECT_CALL(store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "mongo.test.cmd.insert.reply_time_ms"), _));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    ReplyMessagePtr message(new ReplyMessageImpl(0, 0));
    message->flags(0b11);
    message->cursorId(1);
    message->documents().push_back(Bson::DocumentImpl::create()->addString("hello", "world"));
    filter_->callbacks_->decodeReply(std::move(message));
  });
  filter_->onWrite(fake_data_, false);

  EXPECT_EQ(1U, store_.counter("mongo.test.cmd.insert.total").value());
}

TEST_F(MongoProxyFilterTest, CallingFunctionStats) {
  initializeFilter();

  std::string json = R"EOF(
    {
      "hostname":"api-production-iad-canary",
      "httpUniqueId":"VqqX7H8AAQEAAE@8EUkAAAAR",
      "callingFunction":"getByMongoId"
    }
  )EOF";

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addString("$comment", std::move(json)));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_EQ(1U, store_.counter("mongo.test.collection.test.query.total").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.collection.test.query.scatter_get").value());
  EXPECT_EQ(1U,
            store_.counter("mongo.test.collection.test.callsite.getByMongoId.query.total").value());
  EXPECT_EQ(
      1U,
      store_.counter("mongo.test.collection.test.callsite.getByMongoId.query.scatter_get").value());

  EXPECT_CALL(
      store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "mongo.test.collection.test.query.reply_num_docs"), 1));
  EXPECT_CALL(
      store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "mongo.test.collection.test.query.reply_size"), 22));
  EXPECT_CALL(
      store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "mongo.test.collection.test.query.reply_time_ms"), _));
  EXPECT_CALL(store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name,
                           "mongo.test.collection.test.callsite.getByMongoId.query.reply_num_docs"),
                  1));
  EXPECT_CALL(store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name,
                           "mongo.test.collection.test.callsite.getByMongoId.query.reply_size"),
                  22));
  EXPECT_CALL(store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name,
                           "mongo.test.collection.test.callsite.getByMongoId.query.reply_time_ms"),
                  _));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    ReplyMessagePtr message(new ReplyMessageImpl(0, 0));
    message->flags(0b11);
    message->cursorId(1);
    message->documents().push_back(Bson::DocumentImpl::create()->addString("hello", "world"));
    filter_->callbacks_->decodeReply(std::move(message));
  });
  filter_->onWrite(fake_data_, false);
}

TEST_F(MongoProxyFilterTest, MultiGet) {
  initializeFilter();

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addDocument(
        "_id", Bson::DocumentImpl::create()->addArray("$in", Bson::DocumentImpl::create())));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_EQ(1U, store_.counter("mongo.test.op_query_multi_get").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.collection.test.query.multi_get").value());
}

TEST_F(MongoProxyFilterTest, MaxTime) {
  initializeFilter();

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addInt32("$maxTimeMS", 100));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_EQ(0U, store_.counter("mongo.test.op_query_no_max_time").value());
}

TEST_F(MongoProxyFilterTest, MaxTimeCursor) {
  initializeFilter();

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addInt32("maxTimeMS", 500));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_EQ(0U, store_.counter("mongo.test.op_query_no_max_time").value());
}

TEST_F(MongoProxyFilterTest, DecodeError) {
  initializeFilter();

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    throw EnvoyException("bad decode");
  });
  filter_->onData(fake_data_, false);

  // Should not call decode again.
  filter_->onData(fake_data_, false);

  EXPECT_EQ(1U, store_.counter("mongo.test.decoding_error").value());
}

TEST_F(MongoProxyFilterTest, ConcurrentQueryWithDrainClose) {
  // This test covers the legacy path where drain-close is decided by polling the DrainDecision.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.use_connection_event_drain", "false"}});
  initializeFilter();

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(1, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));

    message = std::make_unique<QueryMessageImpl>(2, 0);
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);
  EXPECT_EQ(
      2U, store_.gauge("mongo.test.op_query_active", Stats::Gauge::ImportMode::Accumulate).value());

  Event::MockTimer* drain_timer = nullptr;
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    ReplyMessagePtr message(new ReplyMessageImpl(0, 1));
    message->flags(0b11);
    message->cursorId(1);
    message->documents().push_back(Bson::DocumentImpl::create()->addString("hello", "world"));
    filter_->callbacks_->decodeReply(std::move(message));

    message = std::make_unique<ReplyMessageImpl>(0, 2);
    message->flags(0b11);
    message->cursorId(1);
    message->documents().push_back(Bson::DocumentImpl::create()->addString("hello", "world"));
    ON_CALL(runtime_.snapshot_, featureEnabled("mongo.drain_close_enabled", 100))
        .WillByDefault(Return(true));
    EXPECT_CALL(drain_decision_, drainClose(Network::DrainDirection::All)).WillOnce(Return(true));
    drain_timer = new Event::MockTimer(&read_filter_callbacks_.connection_.dispatcher_);
    EXPECT_CALL(*drain_timer, enableTimer(std::chrono::milliseconds(0), _));
    filter_->callbacks_->decodeReply(std::move(message));
  });
  filter_->onWrite(fake_data_, false);

  EXPECT_CALL(read_filter_callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));
  EXPECT_CALL(*drain_timer, disableTimer());
  drain_timer->invokeCallback();

  EXPECT_EQ(
      0U, store_.gauge("mongo.test.op_query_active", Stats::Gauge::ImportMode::Accumulate).value());
  EXPECT_EQ(1U, store_.counter("mongo.test.cx_drain_close").value());
}

// Equivalent of ConcurrentQueryWithDrainClose exercising the connection-level drain path: instead
// of polling the DrainDecision, the connection is notified via onDrain() and the filter decides to
// drain-close from that event. Uses an Immediate strategy so the decision is deterministic.
TEST_F(MongoProxyFilterTest, ConcurrentQueryWithConnectionLevelDrainClose) {
  initializeFilter();

  // Notify the connection that it is being drained. The connection-level path is consulted instead
  // of drain_decision_.drainClose(), which must therefore never be called.
  EXPECT_CALL(drain_decision_, drainClose(_)).Times(0);
  read_filter_callbacks_.connection_.raiseConnectionDrain(
      Network::ConnectionDrainEvent{{}, Server::DrainStrategy::Immediate});

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(1, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create());
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);
  EXPECT_EQ(
      1U, store_.gauge("mongo.test.op_query_active", Stats::Gauge::ImportMode::Accumulate).value());

  Event::MockTimer* drain_timer = nullptr;
  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    ReplyMessagePtr message(new ReplyMessageImpl(0, 1));
    message->flags(0b11);
    message->cursorId(1);
    message->documents().push_back(Bson::DocumentImpl::create()->addString("hello", "world"));
    ON_CALL(runtime_.snapshot_, featureEnabled("mongo.drain_close_enabled", 100))
        .WillByDefault(Return(true));
    drain_timer = new Event::MockTimer(&read_filter_callbacks_.connection_.dispatcher_);
    EXPECT_CALL(*drain_timer, enableTimer(std::chrono::milliseconds(0), _));
    filter_->callbacks_->decodeReply(std::move(message));
  });
  filter_->onWrite(fake_data_, false);

  EXPECT_CALL(read_filter_callbacks_.connection_, close(Network::ConnectionCloseType::FlushWrite));
  EXPECT_CALL(*drain_timer, disableTimer());
  drain_timer->invokeCallback();

  EXPECT_EQ(
      0U, store_.gauge("mongo.test.op_query_active", Stats::Gauge::ImportMode::Accumulate).value());
  EXPECT_EQ(1U, store_.counter("mongo.test.cx_drain_close").value());
}

TEST_F(MongoProxyFilterTest, EmptyActiveQueryList) {
  initializeFilter();

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.$cmd");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addString("query", "bar"));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    ReplyMessagePtr message(new ReplyMessageImpl(0, 0));
    message->flags(0b11);
    message->cursorId(1);
    message->documents().push_back(Bson::DocumentImpl::create()->addString("hello", "world"));
    filter_->callbacks_->decodeReply(std::move(message));
  });
  filter_->onWrite(fake_data_, false);
  read_filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
  EXPECT_EQ(0U, store_.counter("mongo.test.cx_destroy_local_with_active_rq").value());
  EXPECT_EQ(0U, store_.counter("mongo.test.cx_destroy_remote_with_active_rq").value());
}

TEST_F(MongoProxyFilterTest, ConnectionDestroyLocal) {
  setupDelayFault(true);
  initializeFilter();

  Event::MockTimer* delay_timer =
      new Event::MockTimer(&read_filter_callbacks_.connection_.dispatcher_);
  EXPECT_CALL(*delay_timer, enableTimer(std::chrono::milliseconds(10), _));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addDocument(
        "_id", Bson::DocumentImpl::create()->addArray("$in", Bson::DocumentImpl::create())));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*delay_timer, disableTimer());
  read_filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::RemoteClose);
  EXPECT_EQ(0U, store_.counter("mongo.test.cx_destroy_local_with_active_rq").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.cx_destroy_remote_with_active_rq").value());
}

TEST_F(MongoProxyFilterTest, ConnectionDestroyRemote) {
  setupDelayFault(true);
  initializeFilter();

  Event::MockTimer* delay_timer =
      new Event::MockTimer(&read_filter_callbacks_.connection_.dispatcher_);
  EXPECT_CALL(*delay_timer, enableTimer(std::chrono::milliseconds(10), _));

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addDocument(
        "_id", Bson::DocumentImpl::create()->addArray("$in", Bson::DocumentImpl::create())));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*delay_timer, disableTimer());
  read_filter_callbacks_.connection_.raiseEvent(Network::ConnectionEvent::LocalClose);
  EXPECT_EQ(0U, store_.counter("mongo.test.cx_destroy_remote_with_active_rq").value());
  EXPECT_EQ(1U, store_.counter("mongo.test.cx_destroy_local_with_active_rq").value());
}

// The dynamic stats carry the command, collection and callsite as explicit per-stat tags. The
// isolated test store drops scope-level tags, so the prefix tag and its removal from the
// tag-extracted names are only observable in the integration test, which covers both stats modes.
TEST_F(MongoProxyFilterTest, StatsAreTagged) {
  initializeFilter();

  std::string json = R"EOF(
    {
      "callingFunction":"getByMongoId"
    }
  )EOF";

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(0, 0));
    message->fullCollectionName("db.test");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addString("$comment", std::move(json)));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  EXPECT_CALL(*filter_->decoder_, onData(_)).WillOnce([&](Buffer::Instance&) -> void {
    QueryMessagePtr message(new QueryMessageImpl(1, 0));
    message->fullCollectionName("db.$cmd");
    message->flags(0b1110010);
    message->query(Bson::DocumentImpl::create()->addString("insert", "bar"));
    filter_->callbacks_->decodeQuery(std::move(message));
  });
  filter_->onData(fake_data_, false);

  auto expect_tags = [&](const std::string& name, const std::string& tag_extracted_name,
                         const std::vector<std::pair<std::string, std::string>>& expected_tags) {
    const Stats::CounterSharedPtr counter = TestUtility::findCounter(store_, name);
    ASSERT_NE(counter, nullptr) << "no counter named '" << name << "'";
    EXPECT_EQ(tag_extracted_name, counter->tagExtractedName()) << " for stat '" << name << "'";
    std::vector<std::pair<std::string, std::string>> actual_tags;
    for (const Stats::Tag& tag : counter->tags()) {
      actual_tags.emplace_back(tag.name_, tag.value_);
    }
    EXPECT_EQ(expected_tags, actual_tags) << " for stat '" << name << "'";
  };

  expect_tags("mongo.test.cmd.insert.total", "mongo.test.cmd.total",
              {{"envoy.mongo_cmd", "insert"}});
  expect_tags("mongo.test.collection.test.query.total", "mongo.test.collection.query.total",
              {{"envoy.mongo_collection", "test"}});
  expect_tags("mongo.test.collection.test.callsite.getByMongoId.query.total",
              "mongo.test.collection.callsite.query.total",
              {{"envoy.mongo_collection", "test"}, {"envoy.mongo_callsite", "getByMongoId"}});
}

} // namespace MongoProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
