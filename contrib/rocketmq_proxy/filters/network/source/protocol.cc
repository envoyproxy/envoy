#include "contrib/rocketmq_proxy/filters/network/source/protocol.h"

#include <limits>
#include <string>

#include "source/common/common/assert.h"
#include "source/common/common/enum_to_int.h"

#include "absl/strings/numbers.h"
#include "contrib/rocketmq_proxy/filters/network/source/constant.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace RocketmqProxy {

namespace {

using FieldMap = Protobuf::Map<std::string, Protobuf::Value>;

// Reads a string. Returns false if the field is missing.
bool readString(const FieldMap& members, const std::string& key, std::string& value) {
  const auto it = members.find(key);
  if (it == members.end()) {
    return false;
  }
  value = it->second.string_value();
  return true;
}

// Reads a signed integer that is encoded as a number or as a string. Returns false if the field is
// missing or if it is not an integer of the given type.
template <class T> bool readInteger(const FieldMap& members, const std::string& key, T& value) {
  const auto it = members.find(key);
  if (it == members.end()) {
    return false;
  }
  if (it->second.kind_case() == Protobuf::Value::kNumberValue) {
    const double number = it->second.number_value();
    // The minimum is a power of two, so it has an exact representation as double.
    constexpr double min = static_cast<double>(std::numeric_limits<T>::min());
    if (!(number >= min && number < -min)) {
      return false;
    }
    value = static_cast<T>(number);
    return true;
  }
  return absl::SimpleAtoi(it->second.string_value(), &value);
}

// Same as readInteger(), but the value is not changed if the field is missing.
template <class T>
bool readOptionalInteger(const FieldMap& members, const std::string& key, T& value) {
  return !members.contains(key) || readInteger(members, key, value);
}

// Reads a boolean that is encoded as a boolean or as a string. The value is not changed if the
// field is missing.
void readOptionalBool(const FieldMap& members, const std::string& key, bool& value) {
  const auto it = members.find(key);
  if (it == members.end()) {
    return;
  }
  value = it->second.kind_case() == Protobuf::Value::kBoolValue
              ? it->second.bool_value()
              : it->second.string_value() == "true";
}

} // namespace

void SendMessageRequestHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  switch (version_) {
  case SendMessageRequestVersion::V1: {
    Protobuf::Value producer_group_v;
    producer_group_v.set_string_value(producer_group_);
    members["producerGroup"] = producer_group_v;

    Protobuf::Value topic_v;
    topic_v.set_string_value(topic_.c_str(), topic_.length());
    members["topic"] = topic_v;

    Protobuf::Value default_topic_v;
    default_topic_v.set_string_value(default_topic_);
    members["defaultTopic"] = default_topic_v;

    Protobuf::Value default_topic_queue_number_v;
    default_topic_queue_number_v.set_number_value(default_topic_queue_number_);
    members["defaultTopicQueueNums"] = default_topic_queue_number_v;

    Protobuf::Value queue_id_v;
    queue_id_v.set_number_value(queue_id_);
    members["queueId"] = queue_id_v;

    Protobuf::Value sys_flag_v;
    sys_flag_v.set_number_value(sys_flag_);
    members["sysFlag"] = sys_flag_v;

    Protobuf::Value born_timestamp_v;
    born_timestamp_v.set_number_value(born_timestamp_);
    members["bornTimestamp"] = born_timestamp_v;

    Protobuf::Value flag_v;
    flag_v.set_number_value(flag_);
    members["flag"] = flag_v;

    if (!properties_.empty()) {
      Protobuf::Value properties_v;
      properties_v.set_string_value(properties_.c_str(), properties_.length());
      members["properties"] = properties_v;
    }

    if (reconsume_time_ > 0) {
      Protobuf::Value reconsume_times_v;
      reconsume_times_v.set_number_value(reconsume_time_);
      members["reconsumeTimes"] = reconsume_times_v;
    }

    if (unit_mode_) {
      Protobuf::Value unit_mode_v;
      unit_mode_v.set_bool_value(unit_mode_);
      members["unitMode"] = unit_mode_v;
    }

    if (batch_) {
      Protobuf::Value batch_v;
      batch_v.set_bool_value(batch_);
      members["batch"] = batch_v;
    }

    if (max_reconsume_time_ > 0) {
      Protobuf::Value max_reconsume_time_v;
      max_reconsume_time_v.set_number_value(max_reconsume_time_);
      members["maxReconsumeTimes"] = max_reconsume_time_v;
    }
    break;
  }
  case SendMessageRequestVersion::V2: {
    Protobuf::Value producer_group_v;
    producer_group_v.set_string_value(producer_group_.c_str(), producer_group_.length());
    members["a"] = producer_group_v;

    Protobuf::Value topic_v;
    topic_v.set_string_value(topic_.c_str(), topic_.length());
    members["b"] = topic_v;

    Protobuf::Value default_topic_v;
    default_topic_v.set_string_value(default_topic_.c_str(), default_topic_.length());
    members["c"] = default_topic_v;

    Protobuf::Value default_topic_queue_number_v;
    default_topic_queue_number_v.set_number_value(default_topic_queue_number_);
    members["d"] = default_topic_queue_number_v;

    Protobuf::Value queue_id_v;
    queue_id_v.set_number_value(queue_id_);
    members["e"] = queue_id_v;

    Protobuf::Value sys_flag_v;
    sys_flag_v.set_number_value(sys_flag_);
    members["f"] = sys_flag_v;

    Protobuf::Value born_timestamp_v;
    born_timestamp_v.set_number_value(born_timestamp_);
    members["g"] = born_timestamp_v;

    Protobuf::Value flag_v;
    flag_v.set_number_value(flag_);
    members["h"] = flag_v;

    if (!properties_.empty()) {
      Protobuf::Value properties_v;
      properties_v.set_string_value(properties_.c_str(), properties_.length());
      members["i"] = properties_v;
    }

    if (reconsume_time_ > 0) {
      Protobuf::Value reconsume_times_v;
      reconsume_times_v.set_number_value(reconsume_time_);
      members["j"] = reconsume_times_v;
    }

    if (unit_mode_) {
      Protobuf::Value unit_mode_v;
      unit_mode_v.set_bool_value(unit_mode_);
      members["k"] = unit_mode_v;
    }

    if (batch_) {
      Protobuf::Value batch_v;
      batch_v.set_bool_value(batch_);
      members["m"] = batch_v;
    }

    if (max_reconsume_time_ > 0) {
      Protobuf::Value max_reconsume_time_v;
      max_reconsume_time_v.set_number_value(max_reconsume_time_);
      members["l"] = max_reconsume_time_v;
    }
    break;
  }
  default:
    break;
  }
}

bool SendMessageRequestHeader::decode(const Protobuf::Value& ext_fields) {
  const auto& members = ext_fields.struct_value().fields();
  switch (version_) {
  case SendMessageRequestVersion::V1:
    // Optional string.
    readString(members, "properties", properties_);
    readOptionalBool(members, "unitMode", unit_mode_);
    readOptionalBool(members, "batch", batch_);
    return readString(members, "producerGroup", producer_group_) &&
           readString(members, "topic", topic_) &&
           readString(members, "defaultTopic", default_topic_) &&
           readInteger(members, "defaultTopicQueueNums", default_topic_queue_number_) &&
           readInteger(members, "queueId", queue_id_) &&
           readInteger(members, "sysFlag", sys_flag_) &&
           readInteger(members, "bornTimestamp", born_timestamp_) &&
           readInteger(members, "flag", flag_) &&
           readOptionalInteger(members, "reconsumeTimes", reconsume_time_) &&
           readOptionalInteger(members, "maxReconsumeTimes", max_reconsume_time_);
  case SendMessageRequestVersion::V2:
    // Optional string.
    readString(members, "i", properties_);
    readOptionalBool(members, "k", unit_mode_);
    readOptionalBool(members, "m", batch_);
    return readString(members, "a", producer_group_) && readString(members, "b", topic_) &&
           readString(members, "c", default_topic_) &&
           readInteger(members, "d", default_topic_queue_number_) &&
           readInteger(members, "e", queue_id_) && readInteger(members, "f", sys_flag_) &&
           readInteger(members, "g", born_timestamp_) && readInteger(members, "h", flag_) &&
           readOptionalInteger(members, "j", reconsume_time_) &&
           readOptionalInteger(members, "l", max_reconsume_time_);
  default:
    ENVOY_LOG(error, "Unknown SendMessageRequestVersion: {}", static_cast<int>(version_));
    return false;
  }
}

void SendMessageResponseHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  ASSERT(!msg_id_.empty());
  Protobuf::Value msg_id_v;
  msg_id_v.set_string_value(msg_id_.c_str(), msg_id_.length());
  members["msgId"] = msg_id_v;

  ASSERT(queue_id_ >= 0);
  Protobuf::Value queue_id_v;
  queue_id_v.set_number_value(queue_id_);
  members["queueId"] = queue_id_v;

  ASSERT(queue_offset_ >= 0);
  Protobuf::Value queue_offset_v;
  queue_offset_v.set_number_value(queue_offset_);
  members["queueOffset"] = queue_offset_v;

  if (!transaction_id_.empty()) {
    Protobuf::Value transaction_id_v;
    transaction_id_v.set_string_value(transaction_id_.c_str(), transaction_id_.length());
    members["transactionId"] = transaction_id_v;
  }
}

bool SendMessageResponseHeader::decode(const Protobuf::Value& ext_fields) {
  const auto& members = ext_fields.struct_value().fields();
  // Optional string.
  readString(members, "transactionId", transaction_id_);
  return readString(members, "msgId", msg_id_) && readInteger(members, "queueId", queue_id_) &&
         readInteger(members, "queueOffset", queue_offset_);
}

void GetRouteInfoRequestHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  Protobuf::Value topic_v;
  topic_v.set_string_value(topic_.c_str(), topic_.length());
  members["topic"] = topic_v;
}

bool GetRouteInfoRequestHeader::decode(const Protobuf::Value& ext_fields) {
  return readString(ext_fields.struct_value().fields(), "topic", topic_);
}

void PopMessageRequestHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  ASSERT(!consumer_group_.empty());
  Protobuf::Value consumer_group_v;
  consumer_group_v.set_string_value(consumer_group_.c_str(), consumer_group_.size());
  members["consumerGroup"] = consumer_group_v;

  ASSERT(!topic_.empty());
  Protobuf::Value topicNode;
  topicNode.set_string_value(topic_.c_str(), topic_.length());
  members["topic"] = topicNode;

  Protobuf::Value queue_id_v;
  queue_id_v.set_number_value(queue_id_);
  members["queueId"] = queue_id_v;

  Protobuf::Value max_msg_nums_v;
  max_msg_nums_v.set_number_value(max_msg_nums_);
  members["maxMsgNums"] = max_msg_nums_v;

  Protobuf::Value invisible_time_v;
  invisible_time_v.set_number_value(invisible_time_);
  members["invisibleTime"] = invisible_time_v;

  Protobuf::Value poll_time_v;
  poll_time_v.set_number_value(poll_time_);
  members["pollTime"] = poll_time_v;

  Protobuf::Value born_time_v;
  born_time_v.set_number_value(born_time_);
  members["bornTime"] = born_time_v;

  Protobuf::Value init_mode_v;
  init_mode_v.set_number_value(init_mode_);
  members["initMode"] = init_mode_v;

  if (!exp_type_.empty()) {
    Protobuf::Value exp_type_v;
    exp_type_v.set_string_value(exp_type_.c_str(), exp_type_.size());
    members["expType"] = exp_type_v;
  }

  if (!exp_.empty()) {
    Protobuf::Value exp_v;
    exp_v.set_string_value(exp_.c_str(), exp_.size());
    members["exp"] = exp_v;
  }
}

bool PopMessageRequestHeader::decode(const Protobuf::Value& ext_fields) {
  const auto& members = ext_fields.struct_value().fields();
  // Optional strings.
  readString(members, "expType", exp_type_);
  readString(members, "exp", exp_);
  return readString(members, "consumerGroup", consumer_group_) &&
         readString(members, "topic", topic_) && readInteger(members, "queueId", queue_id_) &&
         readInteger(members, "maxMsgNums", max_msg_nums_) &&
         readInteger(members, "invisibleTime", invisible_time_) &&
         readInteger(members, "pollTime", poll_time_) &&
         readInteger(members, "bornTime", born_time_) &&
         readInteger(members, "initMode", init_mode_);
}

void PopMessageResponseHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  Protobuf::Value pop_time_v;
  pop_time_v.set_number_value(pop_time_);
  members["popTime"] = pop_time_v;

  Protobuf::Value invisible_time_v;
  invisible_time_v.set_number_value(invisible_time_);
  members["invisibleTime"] = invisible_time_v;

  Protobuf::Value revive_qid_v;
  revive_qid_v.set_number_value(revive_qid_);
  members["reviveQid"] = revive_qid_v;

  Protobuf::Value rest_num_v;
  rest_num_v.set_number_value(rest_num_);
  members["restNum"] = rest_num_v;

  if (!start_offset_info_.empty()) {
    Protobuf::Value start_offset_info_v;
    start_offset_info_v.set_string_value(start_offset_info_.c_str(), start_offset_info_.size());
    members["startOffsetInfo"] = start_offset_info_v;
  }

  if (!msg_off_set_info_.empty()) {
    Protobuf::Value msg_offset_info_v;
    msg_offset_info_v.set_string_value(msg_off_set_info_.c_str(), msg_off_set_info_.size());
    members["msgOffsetInfo"] = msg_offset_info_v;
  }

  if (!order_count_info_.empty()) {
    Protobuf::Value order_count_info_v;
    order_count_info_v.set_string_value(order_count_info_.c_str(), order_count_info_.size());
    members["orderCountInfo"] = order_count_info_v;
  }
}

bool PopMessageResponseHeader::decode(const Protobuf::Value& ext_fields) {
  const auto& members = ext_fields.struct_value().fields();
  // Optional strings.
  readString(members, "startOffsetInfo", start_offset_info_);
  readString(members, "msgOffsetInfo", msg_off_set_info_);
  readString(members, "orderCountInfo", order_count_info_);
  return readInteger(members, "popTime", pop_time_) &&
         readInteger(members, "invisibleTime", invisible_time_) &&
         readInteger(members, "reviveQid", revive_qid_) &&
         readInteger(members, "restNum", rest_num_);
}

void AckMessageRequestHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  ASSERT(!consumer_group_.empty());
  Protobuf::Value consumer_group_v;
  consumer_group_v.set_string_value(consumer_group_.c_str(), consumer_group_.size());
  members["consumerGroup"] = consumer_group_v;

  ASSERT(!topic_.empty());
  Protobuf::Value topic_v;
  topic_v.set_string_value(topic_.c_str(), topic_.size());
  members["topic"] = topic_v;

  ASSERT(queue_id_ >= 0);
  Protobuf::Value queue_id_v;
  queue_id_v.set_number_value(queue_id_);
  members["queueId"] = queue_id_v;

  ASSERT(!extra_info_.empty());
  Protobuf::Value extra_info_v;
  extra_info_v.set_string_value(extra_info_.c_str(), extra_info_.size());
  members["extraInfo"] = extra_info_v;

  ASSERT(offset_ >= 0);
  Protobuf::Value offset_v;
  offset_v.set_number_value(offset_);
  members["offset"] = offset_v;
}

bool AckMessageRequestHeader::decode(const Protobuf::Value& ext_fields) {
  const auto& members = ext_fields.struct_value().fields();
  return readString(members, "consumerGroup", consumer_group_) &&
         readString(members, "topic", topic_) && readInteger(members, "queueId", queue_id_) &&
         readString(members, "extraInfo", extra_info_) && readInteger(members, "offset", offset_);
}

void UnregisterClientRequestHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  ASSERT(!client_id_.empty());
  Protobuf::Value client_id_v;
  client_id_v.set_string_value(client_id_.c_str(), client_id_.size());
  members["clientID"] = client_id_v;

  ASSERT(!producer_group_.empty() || !consumer_group_.empty());
  if (!producer_group_.empty()) {
    Protobuf::Value producer_group_v;
    producer_group_v.set_string_value(producer_group_.c_str(), producer_group_.size());
    members["producerGroup"] = producer_group_v;
  }

  if (!consumer_group_.empty()) {
    Protobuf::Value consumer_group_v;
    consumer_group_v.set_string_value(consumer_group_.c_str(), consumer_group_.size());
    members["consumerGroup"] = consumer_group_v;
  }
}

bool UnregisterClientRequestHeader::decode(const Protobuf::Value& ext_fields) {
  const auto& members = ext_fields.struct_value().fields();
  const bool has_consumer_group = readString(members, "consumerGroup", consumer_group_);
  const bool has_producer_group = readString(members, "producerGroup", producer_group_);
  return readString(members, "clientID", client_id_) && (has_consumer_group || has_producer_group);
}

void GetConsumerListByGroupResponseBody::encode(Protobuf::Struct& root) {
  auto& members = *(root.mutable_fields());

  Protobuf::Value consumer_id_list_v;
  auto member_list = consumer_id_list_v.mutable_list_value();
  for (const auto& consumerId : consumer_id_list_) {
    auto consumer_id_v = new Protobuf::Value;
    consumer_id_v->set_string_value(consumerId.c_str(), consumerId.size());
    member_list->mutable_values()->AddAllocated(consumer_id_v);
  }
  members["consumerIdList"] = consumer_id_list_v;
}

bool HeartbeatData::decode(Protobuf::Struct& doc) {
  const auto& members = doc.fields();
  if (!members.contains("clientID")) {
    return false;
  }

  client_id_ = members.at("clientID").string_value();

  if (members.contains("consumerDataSet")) {
    auto& consumer_data_list = members.at("consumerDataSet").list_value().values();
    for (const auto& it : consumer_data_list) {
      if (it.struct_value().fields().contains("groupName")) {
        consumer_groups_.push_back(it.struct_value().fields().at("groupName").string_value());
      }
    }
  }
  return true;
}

void HeartbeatData::encode(Protobuf::Struct& root) {
  auto& members = *(root.mutable_fields());

  Protobuf::Value client_id_v;
  client_id_v.set_string_value(client_id_.c_str(), client_id_.size());
  members["clientID"] = client_id_v;
}

void GetConsumerListByGroupRequestHeader::encode(Protobuf::Value& root) {
  auto& members = *(root.mutable_struct_value()->mutable_fields());

  Protobuf::Value consumer_group_v;
  consumer_group_v.set_string_value(consumer_group_.c_str(), consumer_group_.size());
  members["consumerGroup"] = consumer_group_v;
}

bool GetConsumerListByGroupRequestHeader::decode(const Protobuf::Value& ext_fields) {
  return readString(ext_fields.struct_value().fields(), "consumerGroup", consumer_group_);
}

void MetadataHelper::parseRequest(RemotingCommandPtr& request, MessageMetadataSharedPtr metadata) {
  metadata->setOneWay(request->isOneWay());
  CommandCustomHeader* custom_header = request->customHeader();

  auto route_command_custom_header = request->typedCustomHeader<RoutingCommandCustomHeader>();
  if (route_command_custom_header != nullptr) {
    metadata->setTopicName(route_command_custom_header->topic());
  }

  const uint64_t code = request->code();
  metadata->headers().addCopy(Http::LowerCaseString("code"), code);

  if (enumToInt(RequestCode::AckMessage) == code) {
    metadata->headers().addCopy(Http::LowerCaseString(RocketmqConstants::get().BrokerName),
                                custom_header->targetBrokerName());
    metadata->headers().addCopy(Http::LowerCaseString(RocketmqConstants::get().BrokerId),
                                custom_header->targetBrokerId());
  }
}

} // namespace RocketmqProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
