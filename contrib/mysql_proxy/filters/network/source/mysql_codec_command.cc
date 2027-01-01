#include "contrib/mysql_proxy/filters/network/source/mysql_codec_command.h"

#include "envoy/buffer/buffer.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/logger.h"
#include "source/common/common/macros.h"

#include "contrib/mysql_proxy/filters/network/source/mysql_codec.h"
#include "contrib/mysql_proxy/filters/network/source/mysql_utils.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace MySQLProxy {

Command::Cmd Command::parseCmd(Buffer::Instance& data) {
  uint8_t cmd;
  if (BufferHelper::readUint8(data, cmd) != DecodeStatus::Success) {
    return Command::Cmd::Null;
  }
  return static_cast<Command::Cmd>(cmd);
}

void Command::setCmd(Command::Cmd cmd) { cmd_ = cmd; }

void Command::setDb(const std::string& db) { db_ = db; }

// Drains the query attributes which precede the text of a COM_QUERY. See
// https://dev.mysql.com/doc/dev/mysql-server/latest/page_protocol_com_query.html.
DecodeStatus Command::skipQueryAttributes(Buffer::Instance& buffer) {
  uint64_t parameter_count;
  uint64_t parameter_set_count;
  if (BufferHelper::readLengthEncodedInteger(buffer, parameter_count) != DecodeStatus::Success ||
      BufferHelper::readLengthEncodedInteger(buffer, parameter_set_count) !=
          DecodeStatus::Success) {
    return DecodeStatus::Failure;
  }
  if (parameter_count == 0) {
    return DecodeStatus::Success;
  }
  // Every parameter takes more than one byte, so a larger count is malformed.
  if (parameter_count > buffer.length()) {
    return DecodeStatus::Failure;
  }

  std::vector<uint8_t> null_bitmap;
  uint8_t new_params_bind_flag;
  if (BufferHelper::readVectorBySize(buffer, (parameter_count + 7) / 8, null_bitmap) !=
          DecodeStatus::Success ||
      BufferHelper::readUint8(buffer, new_params_bind_flag) != DecodeStatus::Success ||
      new_params_bind_flag != 1) {
    return DecodeStatus::Failure;
  }

  std::vector<uint8_t> types;
  types.reserve(parameter_count);
  for (uint64_t i = 0; i < parameter_count; ++i) {
    // The upper byte only tells whether the value is unsigned.
    uint16_t type_and_flag;
    uint64_t name_length;
    if (BufferHelper::readUint16(buffer, type_and_flag) != DecodeStatus::Success ||
        BufferHelper::readLengthEncodedInteger(buffer, name_length) != DecodeStatus::Success ||
        BufferHelper::skipBytes(buffer, name_length) != DecodeStatus::Success) {
      return DecodeStatus::Failure;
    }
    types.push_back(type_and_flag & 0xff);
  }

  for (uint64_t i = 0; i < parameter_count; ++i) {
    if (null_bitmap[i / 8] & (1 << (i % 8))) {
      continue;
    }
    uint64_t value_length;
    switch (types[i]) {
    case MYSQL_TYPE_NULL:
      value_length = 0;
      break;
    case MYSQL_TYPE_TINY:
      value_length = 1;
      break;
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_YEAR:
      value_length = 2;
      break;
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_FLOAT:
      value_length = 4;
      break;
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_DOUBLE:
      value_length = 8;
      break;
    default:
      // Strings, blobs, decimals, dates and times are preceded by their length.
      if (BufferHelper::readLengthEncodedInteger(buffer, value_length) != DecodeStatus::Success) {
        return DecodeStatus::Failure;
      }
      break;
    }
    if (BufferHelper::skipBytes(buffer, value_length) != DecodeStatus::Success) {
      return DecodeStatus::Failure;
    }
  }
  return DecodeStatus::Success;
}

DecodeStatus Command::parseMessage(Buffer::Instance& buffer, uint32_t len) {
  Command::Cmd cmd = parseCmd(buffer);
  setCmd(cmd);
  if (cmd == Command::Cmd::Null) {
    return DecodeStatus::Failure;
  }

  switch (cmd) {
  case Command::Cmd::InitDb:
  case Command::Cmd::CreateDb:
  case Command::Cmd::DropDb: {
    std::string db;
    BufferHelper::readStringBySize(buffer, len - 1, db);
    setDb(db);
    break;
  }
  case Command::Cmd::Query:
    is_query_ = true;
    BufferHelper::readStringBySize(buffer, len - 1, data_);
    if (has_query_attributes_) {
      Buffer::OwnedImpl payload(data_);
      if (skipQueryAttributes(payload) != DecodeStatus::Success) {
        return DecodeStatus::Failure;
      }
      data_ = payload.toString();
    }
    break;
  case Command::Cmd::StmtPrepare:
    // The text of a prepared statement is never preceded by query attributes.
    is_query_ = true;
    FALLTHRU;
  default:
    BufferHelper::readStringBySize(buffer, len - 1, data_);
    break;
  }
  return DecodeStatus::Success;
}

void Command::setData(const std::string& data) { data_.assign(data); }

void Command::encode(Buffer::Instance& out) const {
  BufferHelper::addUint8(out, static_cast<int>(cmd_));
  switch (cmd_) {
  case Command::Cmd::InitDb:
  case Command::Cmd::CreateDb:
  case Command::Cmd::DropDb: {
    BufferHelper::addString(out, db_);
    break;
  }
  default:
    BufferHelper::addString(out, data_);
    break;
  }
}

DecodeStatus CommandResponse::parseMessage(Buffer::Instance& buffer, uint32_t len) {
  if (BufferHelper::readStringBySize(buffer, len, data_) != DecodeStatus::Success) {
    ENVOY_LOG(debug, "error when parsing command response");
    return DecodeStatus::Failure;
  }
  return DecodeStatus::Success;
}

void CommandResponse::encode(Buffer::Instance& out) const { BufferHelper::addString(out, data_); }

} // namespace MySQLProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
