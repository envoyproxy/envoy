#include <string>

#include "source/extensions/filters/network/mongo_proxy/bson_impl.h"
#include "source/extensions/filters/network/mongo_proxy/codec_impl.h"
#include "source/extensions/filters/network/mongo_proxy/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::ElementsAre;
using testing::IsEmpty;
using testing::Pair;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace MongoProxy {

TEST(QueryMessageInfoTest, FindCommand) {
  std::string json = R"EOF(
    {"hostname":"api-production-iad-canary","httpUniqueId":"VqqX7H8AAQEAAE@8EUkAAAAR","callingFunction":"getByMongoId"}
  )EOF";

  QueryMessageImpl q(0, 0);
  q.fullCollectionName("db.$cmd");
  q.query(Bson::DocumentImpl::create()
              ->addString("find", "foo_collection")
              ->addString("comment", std::move(json))
              ->addDocument("filter", Bson::DocumentImpl::create()->addString("_id", "foo")));
  QueryMessageInfo info(q);
  EXPECT_EQ("", info.command());
  EXPECT_EQ("foo_collection", info.collection());
  EXPECT_EQ("getByMongoId", info.callsite());
  EXPECT_EQ(QueryMessageInfo::QueryType::PrimaryKey, info.type());
}

TEST(QueryMessageInfoTest, Type) {
  {
    QueryMessageImpl q(1, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create());
    QueryMessageInfo info(q);
    EXPECT_EQ(QueryMessageInfo::QueryType::ScatterGet, info.type());
    EXPECT_EQ(1, info.requestId());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addInt32("_id", 2));
    QueryMessageInfo info(q);
    EXPECT_EQ(QueryMessageInfo::QueryType::PrimaryKey, info.type());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addDocument(
        "_id", Bson::DocumentImpl::create()->addArray("$in", Bson::DocumentImpl::create())));
    QueryMessageInfo info(q);
    EXPECT_EQ(QueryMessageInfo::QueryType::MultiGet, info.type());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addDocument("$query", Bson::DocumentImpl::create()));
    QueryMessageInfo info(q);
    EXPECT_EQ(QueryMessageInfo::QueryType::ScatterGet, info.type());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addDocument(
        "$query", Bson::DocumentImpl::create()->addInt32("_id", 2)));
    QueryMessageInfo info(q);
    EXPECT_EQ(QueryMessageInfo::QueryType::PrimaryKey, info.type());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addDocument(
        "$query",
        Bson::DocumentImpl::create()->addDocument(
            "_id", Bson::DocumentImpl::create()->addArray("$in", Bson::DocumentImpl::create()))));
    QueryMessageInfo info(q);
    EXPECT_EQ(QueryMessageInfo::QueryType::MultiGet, info.type());
  }
}

TEST(QueryMessageInfoTest, CollectionFromFullCollectionName) {
  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create());
    QueryMessageInfo info(q);
    EXPECT_EQ("foo", info.collection());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("foo");
    EXPECT_THROW((QueryMessageInfo(q)), EnvoyException);
  }
}

TEST(QueryMessageInfoTest, Callsite) {
  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create());
    QueryMessageInfo info(q);
    EXPECT_EQ("", info.callsite());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addString("$comment", "bad json"));
    QueryMessageInfo info(q);
    EXPECT_EQ("", info.callsite());
  }

  {
    std::string json = R"EOF(
      {"hostname":"api-production-iad-canary","httpUniqueId":"VqqX7H8AAQEAAE@8EUkAAAAR","callingFunction":"getByMongoId"}
    )EOF";

    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addString("$comment", std::move(json)));
    QueryMessageInfo info(q);
    EXPECT_EQ("getByMongoId", info.callsite());
  }
}

TEST(QueryMessageInfoTest, MaxTime) {
  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create());
    QueryMessageInfo info(q);
    EXPECT_EQ(0, info.maxTime());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addInt32("$maxTimeMS", 1212));
    QueryMessageInfo info(q);
    EXPECT_EQ(1212, info.maxTime());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addInt64("$maxTimeMS", 1212));
    QueryMessageInfo info(q);
    EXPECT_EQ(1212, info.maxTime());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addInt64("maxTimeMS", 2400));
    QueryMessageInfo info(q);
    EXPECT_EQ(2400, info.maxTime());
  }
}

TEST(QueryMessageInfoTest, Command) {
  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.$cmd");
    q.query(Bson::DocumentImpl::create()->addString("foo", "bar"));
    QueryMessageInfo info(q);
    EXPECT_EQ("foo", info.command());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.foo");
    q.query(Bson::DocumentImpl::create()->addString("foo", "bar"));
    QueryMessageInfo info(q);
    EXPECT_EQ("", info.command());
  }

  {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.$cmd");
    q.query(Bson::DocumentImpl::create());
    EXPECT_THROW((QueryMessageInfo(q)), EnvoyException);
  }

  std::vector<std::pair<std::string, std::string>> test_cases = {
      {"collstats", "collStats"},         {"dbstats", "dbStats"},
      {"findandmodify", "findAndModify"}, {"getlasterror", "getLastError"},
      {"ismaster", "isMaster"},
  };
  for (const auto& test : test_cases) {
    QueryMessageImpl q(0, 0);
    q.fullCollectionName("db.$cmd");
    q.query(Bson::DocumentImpl::create()->addDocument(
        "$query", Bson::DocumentImpl::create()->addInt32(test.first, 1)));
    QueryMessageInfo info(q);
    EXPECT_EQ(test.second, info.command());
  }
}

TEST(MsgMessageInfoTest, Commands) {
  const std::vector<std::pair<std::string, Operations>> test_cases = {
      {"find", {{"db.test", "query"}}},
      {"aggregate", {{"db.test", "query"}}},
      {"count", {{"db.test", "query"}}},
      {"distinct", {{"db.test", "query"}}},
      {"mapReduce", {{"db.test", "query"}}},
      {"mapreduce", {{"db.test", "query"}}},
      {"insert", {{"db.test", "insert"}}},
      {"update", {{"db.test", "update"}}},
      {"delete", {{"db.test", "delete"}}},
      {"findAndModify", {{"db.test", "query"}, {"db.test", "update"}}},
      {"findandmodify", {{"db.test", "query"}, {"db.test", "update"}}},
      {"drop", {{"db.$cmd", "query"}}},
  };
  for (const auto& [command, operations] : test_cases) {
    MsgMessageImpl message(0, 0);
    message.body(Bson::DocumentImpl::create()->addString(command, "test")->addString("$db", "db"));
    MsgMessageInfo info(message);
    EXPECT_TRUE(info.isCommand());
    EXPECT_EQ(operations, info.operations()) << command;
  }
}

TEST(MsgMessageInfoTest, FindAndModify) {
  const std::vector<std::pair<bool, std::string>> test_cases = {{true, "delete"},
                                                                {false, "update"}};
  for (const auto& [remove, operation] : test_cases) {
    MsgMessageImpl message(0, 0);
    message.body(Bson::DocumentImpl::create()
                     ->addString("findAndModify", "test")
                     ->addBoolean("remove", remove)
                     ->addString("$db", "db"));
    EXPECT_EQ((Operations{{"db.test", "query"}, {"db.test", operation}}),
              MsgMessageInfo(message).operations());
  }

  // The server accepts numbers too.
  MsgMessageImpl message(0, 0);
  message.body(Bson::DocumentImpl::create()
                   ->addString("findAndModify", "test")
                   ->addInt32("remove", 1)
                   ->addString("$db", "db"));
  EXPECT_THAT(MsgMessageInfo(message).operations(),
              ElementsAre(Pair("db.test", "delete"), Pair("db.test", "query")));
}

TEST(MsgMessageInfoTest, GetMore) {
  MsgMessageImpl message(0, 0);
  message.body(Bson::DocumentImpl::create()
                   ->addInt64("getMore", 1234)
                   ->addString("collection", "test")
                   ->addString("$db", "db"));
  EXPECT_THAT(MsgMessageInfo(message).operations(), ElementsAre(Pair("db.test", "query")));

  MsgMessageImpl no_collection(0, 0);
  no_collection.body(
      Bson::DocumentImpl::create()->addInt64("getMore", 1234)->addString("$db", "db"));
  EXPECT_THAT(MsgMessageInfo(no_collection).operations(), ElementsAre(Pair("db.$cmd", "query")));
}

// An aggregation of the database has no collection.
TEST(MsgMessageInfoTest, DatabaseAggregate) {
  MsgMessageImpl message(0, 0);
  message.body(Bson::DocumentImpl::create()->addInt32("aggregate", 1)->addString("$db", "db"));
  EXPECT_THAT(MsgMessageInfo(message).operations(), ElementsAre(Pair("db.$cmd", "query")));
}

TEST(MsgMessageInfoTest, BulkWrite) {
  const auto ns = [](std::string&& name) {
    return Bson::DocumentImpl::create()->addString("ns", std::move(name));
  };
  const auto op = [](const std::string& name, int32_t index) {
    return Bson::DocumentImpl::create()->addInt32(name, index);
  };
  const Operations expected{{"db.a", "insert"}, {"db.a", "delete"}, {"db2.b", "update"}};

  {
    MsgMessageImpl message(0, 0);
    message.body(Bson::DocumentImpl::create()->addInt32("bulkWrite", 1)->addString("$db", "admin"));
    message.documentSequences().push_back(
        {"ops", {op("insert", 0), op("insert", 0), op("update", 1), op("delete", 0)}});
    message.documentSequences().push_back({"nsInfo", {ns("db.a"), ns("db2.b")}});
    EXPECT_EQ(expected, MsgMessageInfo(message).operations());
  }

  // The arrays are in the body.
  {
    MsgMessageImpl message(0, 0);
    message.body(Bson::DocumentImpl::create()
                     ->addInt32("bulkWrite", 1)
                     ->addArray("ops", Bson::DocumentImpl::create()
                                           ->addDocument("0", op("insert", 0))
                                           ->addDocument("1", op("update", 1))
                                           ->addDocument("2", op("delete", 0))
                                           ->addNull("3"))
                     ->addArray("nsInfo", Bson::DocumentImpl::create()
                                              ->addDocument("0", ns("db.a"))
                                              ->addDocument("1", ns("db2.b")))
                     ->addString("$db", "admin"));
    EXPECT_EQ(expected, MsgMessageInfo(message).operations());
  }

  // Operations without a valid namespace.
  {
    MsgMessageImpl message(0, 0);
    message.body(Bson::DocumentImpl::create()->addInt32("bulkWrite", 1)->addString("$db", "admin"));
    message.documentSequences().push_back(
        {"ops",
         {op("insert", -1), op("insert", 1), op("insert", 0), Bson::DocumentImpl::create(),
          Bson::DocumentImpl::create()->addString("insert", "0")}});
    message.documentSequences().push_back({"nsInfo", {Bson::DocumentImpl::create()}});
    EXPECT_THAT(MsgMessageInfo(message).operations(), ElementsAre(Pair("admin.$cmd", "query")));
  }
}

TEST(MsgMessageInfoTest, Reply) {
  MsgMessageImpl message(1, 0);
  message.body(Bson::DocumentImpl::create()->addDouble("ok", 1));
  EXPECT_FALSE(MsgMessageInfo(message).isCommand());
  EXPECT_THAT(MsgMessageInfo(message).operations(), IsEmpty());

  message.body(Bson::DocumentImpl::create());
  EXPECT_FALSE(MsgMessageInfo(message).isCommand());
}

} // namespace MongoProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
