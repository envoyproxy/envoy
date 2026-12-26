#include "source/extensions/filters/network/mongo_proxy/utility.h"

#include <string>
#include <vector>

#include "envoy/common/exception.h"

#include "source/common/common/thread.h"
#include "source/common/json/json_loader.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace MongoProxy {

QueryMessageInfo::QueryMessageInfo(const QueryMessage& query) : request_id_{query.requestId()} {
  // First see if this is a command, if so we are done.
  const Bson::Document* command = parseCommand(query);
  if (command) {
    command_ = command->values().front()->key();

    // Special case the 3.2 'find' command since it is a query.
    if (command_ == "find") {
      command_ = "";
      parseFindCommand(*command);
      // command aliases
    } else if (command_ == "collstats") {
      command_ = "collStats";
    } else if (command_ == "dbstats") {
      command_ = "dbStats";
    } else if (command_ == "findandmodify") {
      command_ = "findAndModify";
    } else if (command_ == "getlasterror") {
      command_ = "getLastError";
    } else if (command_ == "ismaster") {
      command_ = "isMaster";
    }

    return;
  }

  // Standard query.
  collection_ = parseCollection(query.fullCollectionName());
  callsite_ = parseCallingFunction(query);
  max_time_ = parseMaxTime(query);
  type_ = parseType(query);
}

std::string QueryMessageInfo::parseCollection(const std::string& full_collection_name) {
  size_t collection_index = full_collection_name.find('.');
  if (collection_index == std::string::npos) {
    throw EnvoyException("invalid full collection name");
  }

  return full_collection_name.substr(collection_index + 1);
}

int32_t QueryMessageInfo::parseMaxTime(const QueryMessage& query) {
  const Bson::Field* field = query.query()->find("$maxTimeMS");
  if (!field) {
    field = query.query()->find("maxTimeMS");
    if (!field) {
      return 0;
    }
  }

  if (field->type() == Bson::Field::Type::Int32) {
    return field->asInt32();
  } else if (field->type() == Bson::Field::Type::Int64) {
    return static_cast<int32_t>(field->asInt64());
  } else {
    return 0;
  }
}

const Bson::Document* QueryMessageInfo::parseCommand(const QueryMessage& query) {
  if (query.fullCollectionName().find("$cmd") == std::string::npos) {
    return nullptr;
  }

  // See if there is a $query document, and use that to find the command if so.
  const Bson::Document* doc_to_use = query.query();
  const Bson::Field* field = query.query()->find("$query", Bson::Field::Type::Document);
  if (field) {
    doc_to_use = &field->asDocument();
  }

  if (doc_to_use->values().empty()) {
    throw EnvoyException("invalid query command");
  }

  return doc_to_use;
}

std::string QueryMessageInfo::parseCallingFunction(const QueryMessage& query) {
  const Bson::Field* field = query.query()->find("$comment", Bson::Field::Type::String);
  if (!field) {
    return "";
  }

  return parseCallingFunctionJson(field->asString());
}

std::string QueryMessageInfo::parseCallingFunctionJson(const std::string& json_string) {
  TRY_NEEDS_AUDIT {
    Json::ObjectSharedPtr json =
        THROW_OR_RETURN_VALUE(Json::Factory::loadFromString(json_string), Json::ObjectSharedPtr);
    return THROW_OR_RETURN_VALUE(json->getString("callingFunction"), std::string);
  }
  END_TRY catch (...) { return ""; }
}

QueryMessageInfo::QueryType QueryMessageInfo::parseType(const QueryMessage& query) {
  // First check the top level for _id.
  QueryType type = parseTypeFromDocument(*query.query());
  if (type == QueryType::ScatterGet) {
    // If we didn't find it in the top level, see if we have a top level $query element and look
    // there.
    const Bson::Field* field = query.query()->find("$query", Bson::Field::Type::Document);
    if (field) {
      type = parseTypeFromDocument(field->asDocument());
    }
  }

  return type;
}

QueryMessageInfo::QueryType
QueryMessageInfo::parseTypeFromDocument(const Bson::Document& document) {
  const Bson::Field* field = document.find("_id");
  if (!field) {
    return QueryType::ScatterGet;
  }

  // For now we call any query where _id is equal to a non-scalar value a multi get.
  if (field->type() == Bson::Field::Type::Document || field->type() == Bson::Field::Type::Array) {
    return QueryType::MultiGet;
  }

  return QueryType::PrimaryKey;
}

void QueryMessageInfo::parseFindCommand(const Bson::Document& command) {
  collection_ = command.values().front()->asString();
  const Bson::Field* comment = command.find("comment", Bson::Field::Type::String);
  if (comment) {
    callsite_ = parseCallingFunctionJson(comment->asString());
  }

  const Bson::Field* filter = command.find("filter", Bson::Field::Type::Document);
  if (filter) {
    type_ = parseTypeFromDocument(filter->asDocument());
  }
}

MsgMessageInfo::MsgMessageInfo(const MsgMessage& message) {
  // Every command names its database, replies never do.
  const Bson::Document& body = *message.body();
  const Bson::Field* db = body.find("$db", Bson::Field::Type::String);
  if (db == nullptr) {
    return;
  }
  is_command_ = true;

  // The name of the command is the first key. Its value is the collection, with a few exceptions.
  const Bson::Field& command = *body.values().front();
  const Bson::Field* collection = &command;
  const DynamicMetadataKeys& keys = DynamicMetadataKeysSingleton::get();
  std::vector<std::string> operations;
  if (command.key() == "find" || command.key() == "aggregate" || command.key() == "count" ||
      command.key() == "distinct" || command.key() == "mapReduce" || command.key() == "mapreduce") {
    operations = {keys.OperationQuery};
  } else if (command.key() == "getMore") {
    operations = {keys.OperationQuery};
    collection = body.find("collection");
  } else if (command.key() == "insert") {
    operations = {keys.OperationInsert};
  } else if (command.key() == "update") {
    operations = {keys.OperationUpdate};
  } else if (command.key() == "delete") {
    operations = {keys.OperationDelete};
  } else if (command.key() == "findAndModify" || command.key() == "findandmodify") {
    // Returns the document that it updates or removes.
    const Bson::Field* remove = body.find("remove");
    const bool is_update =
        remove == nullptr || (remove->type() == Bson::Field::Type::Boolean && !remove->asBoolean());
    operations = {keys.OperationQuery, is_update ? keys.OperationUpdate : keys.OperationDelete};
  } else if (command.key() == "bulkWrite") {
    parseBulkWrite(message);
  }

  // The collection of a database level aggregation is a number.
  if (collection != nullptr && collection->type() == Bson::Field::Type::String) {
    for (const std::string& operation : operations) {
      operations_.emplace(absl::StrCat(db->asString(), ".", collection->asString()), operation);
    }
  }
  if (operations_.empty()) {
    operations_.emplace(absl::StrCat(db->asString(), ".$cmd"), keys.OperationQuery);
  }
}

void MsgMessageInfo::parseBulkWrite(const MsgMessage& message) {
  // Both arrays are either a document sequence or a part of the body.
  const auto documents = [&message](absl::string_view name) {
    std::vector<const Bson::Document*> result;
    for (const MsgMessage::DocumentSequence& sequence : message.documentSequences()) {
      if (sequence.identifier_ == name) {
        for (const Bson::DocumentSharedPtr& document : sequence.documents_) {
          result.push_back(document.get());
        }
      }
    }
    const Bson::Field* array = message.body()->find(std::string(name), Bson::Field::Type::Array);
    if (array != nullptr) {
      for (const Bson::FieldPtr& field : array->asArray().values()) {
        if (field->type() == Bson::Field::Type::Document) {
          result.push_back(&field->asDocument());
        }
      }
    }
    return result;
  };

  // Every operation starts with its name and the index of the namespace, for example {insert: 0}.
  const std::vector<const Bson::Document*> namespaces = documents("nsInfo");
  for (const Bson::Document* operation : documents("ops")) {
    if (operation->values().empty()) {
      continue;
    }
    const Bson::Field& name = *operation->values().front();
    if (name.type() != Bson::Field::Type::Int32 || name.asInt32() < 0 ||
        static_cast<size_t>(name.asInt32()) >= namespaces.size()) {
      continue;
    }
    const Bson::Field* ns = namespaces[name.asInt32()]->find("ns", Bson::Field::Type::String);
    if (ns != nullptr) {
      // The names are the same as the names of the operations in the metadata.
      operations_.emplace(ns->asString(), name.key());
    }
  }
}

} // namespace MongoProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
