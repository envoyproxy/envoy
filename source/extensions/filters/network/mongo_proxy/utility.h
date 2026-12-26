#pragma once

#include <set>
#include <string>
#include <utility>

#include "source/common/singleton/const_singleton.h"
#include "source/extensions/filters/network/mongo_proxy/codec.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace MongoProxy {

class DynamicMetadataKeys {
public:
  const std::string OperationInsert{"insert"};
  const std::string OperationQuery{"query"};
  const std::string OperationUpdate{"update"};
  const std::string OperationDelete{"delete"};
};

using DynamicMetadataKeysSingleton = ConstSingleton<DynamicMetadataKeys>;

/**
 * Pairs of a resource ("db.collection") and an operation on it. @see DynamicMetadataKeys.
 */
using Operations = std::set<std::pair<std::string, std::string>>;

/**
 * Parses a query into information that can be used for stat gathering.
 */
class QueryMessageInfo {
public:
  enum class QueryType { PrimaryKey, MultiGet, ScatterGet };

  QueryMessageInfo(const QueryMessage& query);

  /**
   * @return the query's request ID.
   */
  int32_t requestId() { return request_id_; }

  /**
   * @return the collection name with the database name removed, or "" if a command.
   */
  const std::string& collection() { return collection_; }

  /**
   * @return calling function if it can be found in the query. The calling function is found by:
   *         1) Looking for a top level query field name $comment
   *         2) Parsing $comment as a JSON string
   *         3) Accessing the 'callingFunction' field in the JSON.
   *         "" is returned if any of the above fails.
   */
  const std::string& callsite() { return callsite_; }

  /**
   * @return the value of maxTimeMS or 0 if not given.
   */
  int32_t maxTime() { return max_time_; }

  /**
   * @return the type of a query message.
   */
  QueryType type() { return type_; }

  /**
   * @return the name of the command if the query is a command, otherwise "".
   */
  const std::string& command() { return command_; }

private:
  std::string parseCallingFunction(const QueryMessage& query);
  std::string parseCallingFunctionJson(const std::string& json_string);
  std::string parseCollection(const std::string& full_collection_name);
  int32_t parseMaxTime(const QueryMessage& query);
  const Bson::Document* parseCommand(const QueryMessage& query);
  void parseFindCommand(const Bson::Document& command);
  QueryType parseType(const QueryMessage& query);
  QueryType parseTypeFromDocument(const Bson::Document& document);

  int32_t request_id_;
  std::string collection_;
  std::string callsite_;
  int32_t max_time_{0};
  QueryType type_{QueryType::ScatterGet};
  std::string command_;
};

/**
 * Parses the command of an OP_MSG message into the operations it performs.
 */
class MsgMessageInfo {
public:
  MsgMessageInfo(const MsgMessage& message);

  /**
   * @return true if the message is a command, false if it is a reply.
   */
  bool isCommand() const { return is_command_; }

  /**
   * @return the operations of the command. If the command does not access the documents of a
   *         collection, this is a query of "db.$cmd", which is the collection that OP_QUERY uses to
   *         send a command.
   */
  const Operations& operations() const { return operations_; }

private:
  void parseBulkWrite(const MsgMessage& message);

  bool is_command_{};
  Operations operations_;
};

} // namespace MongoProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
