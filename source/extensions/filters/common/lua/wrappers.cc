#include "source/extensions/filters/common/lua/wrappers.h"

#include <lua.h>

#include <cstdint>

#include "source/common/common/assert.h"
#include "source/common/common/hex.h"

#include "absl/strings/str_cat.h"
#include "absl/time/time.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Lua {

namespace {

// Builds a Lua table from a list of strings.
template <typename StringList>
void createLuaTableFromStringList(lua_State* state, const StringList& list) {
  lua_createtable(state, list.size(), 0);
  for (size_t i = 0; i < list.size(); i++) {
    lua_pushlstring(state, list[i].data(), list[i].size());
    // After the list[i].data() is pushed to the stack, we need to set the "current element" with
    // that value. The lua_rawseti(state, t, i) helps us to set the value of table t with key i.
    // Given the index of the current element/table in the stack is below the pushed value i.e. -2
    // and the key (refers to where the element is in the table) is i + 1 (note that in Lua index
    // starts from 1), hence we have:
    lua_rawseti(state, -2, i + 1);
  }
}

// By default, LUA_INTEGER is https://en.cppreference.com/w/cpp/types/ptrdiff_t
// (https://github.com/LuaJIT/LuaJIT/blob/8271c643c21d1b2f344e339f559f2de6f3663191/src/luaconf.h#L104),
// which is large enough to hold timestamp-since-epoch in seconds. Note: In Lua, we usually use
// os.time(os.date("!*t")) to get current timestamp-since-epoch in seconds.
int64_t timestampInSeconds(const std::optional<SystemTime>& system_time) {
  return system_time.has_value() ? std::chrono::duration_cast<std::chrono::seconds>(
                                       system_time.value().time_since_epoch())
                                       .count()
                                 : 0;
}
} // namespace

absl::StatusOr<int> BufferWrapper::luaLength(lua_State* state) {
  lua_pushnumber(state, data_.length());
  return 1;
}

absl::StatusOr<int> BufferWrapper::luaGetBytes(lua_State* state) {
  const absl::StatusOr<lua_Integer> index = checkIntegerOrError(state, 2, "getBytes");
  RETURN_IF_NOT_OK_REF(index.status());
  const absl::StatusOr<lua_Integer> length = checkIntegerOrError(state, 3, "getBytes");
  RETURN_IF_NOT_OK_REF(length.status());
  if (*index < 0 || *length < 0 ||
      static_cast<uint64_t>(*index) + static_cast<uint64_t>(*length) > data_.length()) {
    return absl::InvalidArgumentError(
        "index/length must be >= 0 and (index + length) must be <= buffer size");
  }

  // Note: Lua buffer API (`luaL_prepbuffsize`) could reduce copies here, but Envoy
  // uses luajit which does not expose this function.
  std::unique_ptr<char[]> data(new char[*length]);
  data_.copyOut(*index, *length, data.get());
  lua_pushlstring(state, data.get(), *length);
  return 1;
}

absl::StatusOr<int> BufferWrapper::luaSetBytes(lua_State* state) {
  // Read the argument before draining, so that a bad argument leaves the buffer untouched.
  const absl::StatusOr<absl::string_view> bytes = checkStringOrError(state, 2, "setBytes");
  RETURN_IF_NOT_OK_REF(bytes.status());

  if (!is_chunk_) {
    headers_.setContentLength(bytes->size());
  } else if (bytes->size() != data_.length()) {
    // The length of the whole body is not known, and an existing content-length is wrong now. The
    // headers may not have been sent yet, so remove it instead of sending a wrong one.
    headers_.removeContentLength();
  }
  data_.drain(data_.length());
  ASSERT(data_.length() == 0); // Defensive check.
  data_.add(*bytes);
  lua_pushnumber(state, data_.length());
  return 1;
}

void MetadataMapHelper::setValue(lua_State* state, const Protobuf::Value& value) {
  Protobuf::Value::KindCase kind = value.kind_case();

  switch (kind) {
  case Protobuf::Value::kNullValue:
    return lua_pushnil(state);
  case Protobuf::Value::kNumberValue:
    return lua_pushnumber(state, value.number_value());
  case Protobuf::Value::kBoolValue:
    return lua_pushboolean(state, value.bool_value());
  case Protobuf::Value::kStructValue:
    return createTable(state, value.struct_value().fields());
  case Protobuf::Value::kStringValue: {
    const auto& string_value = value.string_value();
    return lua_pushlstring(state, string_value.data(), string_value.size());
  }
  case Protobuf::Value::kListValue: {
    const auto& list = value.list_value();
    const int values_size = list.values_size();

    lua_createtable(state, values_size, 0);
    for (int i = 0; i < values_size; i++) {
      // Here we want to build an array (or a list). Array in lua is just a name for table used in a
      // specific way. Basically we want to have: 'elements' table. Where elements[i] is an entry
      // in that table, where key = i and value = list.values[i].
      //
      // Firstly, we need to push the value to the stack.
      setValue(state, list.values(i));

      // Secondly, after the list.value(i) is pushed to the stack, we need to set the 'current
      // element' with that value. The lua_rawseti(state, t, i) helps us to set the value of table t
      // with key i. Given the index of the current element/table in the stack is below the pushed
      // value i.e. -2 and the key (refers to where the element is in the table) is i + 1 (note that
      // in lua index starts from 1), hence we have:
      lua_rawseti(state, -2, i + 1);
    }
    return;
  }
  case Protobuf::Value::KIND_NOT_SET:
    PANIC("not implemented");
  }
}

void MetadataMapHelper::createTable(lua_State* state,
                                    const Protobuf::Map<std::string, Protobuf::Value>& fields) {
  lua_createtable(state, 0, fields.size());
  for (const auto& field : fields) {
    int top = lua_gettop(state);
    lua_pushlstring(state, field.first.data(), field.first.size());
    setValue(state, field.second);
    lua_settable(state, top);
  }
}

/**
 * Converts the value on top of the Lua stack into a Protobuf::Value.
 * Any Lua types that cannot be directly mapped to Value types will
 * yield an error.
 */
absl::StatusOr<Protobuf::Value> MetadataMapHelper::loadValue(lua_State* state) {
  Protobuf::Value value;
  int type = lua_type(state, -1);

  switch (type) {
  case LUA_TNIL:
    value.set_null_value(Protobuf::NullValue());
    break;
  case LUA_TNUMBER:
    value.set_number_value(static_cast<double>(lua_tonumber(state, -1)));
    break;
  case LUA_TBOOLEAN:
    value.set_bool_value(lua_toboolean(state, -1) != 0);
    break;
  case LUA_TTABLE: {
    int length = MetadataMapHelper::tableLength(state);
    if (length > 0) {
      auto list = MetadataMapHelper::loadList(state, length);
      RETURN_IF_NOT_OK_REF(list.status());
      *value.mutable_list_value() = std::move(*list);
    } else {
      auto struct_value = MetadataMapHelper::loadStruct(state);
      RETURN_IF_NOT_OK_REF(struct_value.status());
      *value.mutable_struct_value() = std::move(*struct_value);
    }
    break;
  }
  case LUA_TSTRING:
    value.set_string_value(lua_tostring(state, -1));
    break;
  default:
    return absl::InvalidArgumentError(
        absl::StrCat("unexpected type '", lua_typename(state, type), "' in dynamicMetadata"));
  }

  return value;
}

/**
 * Returns the length of a Lua table if it's actually shaped like a List,
 * i.e. if all the keys are consecutive number values. Otherwise, returns -1.
 */
int MetadataMapHelper::tableLength(lua_State* state) {
  double max = 0;

  lua_pushnil(state);
  while (lua_next(state, -2) != 0) {
    if (lua_type(state, -2) == LUA_TNUMBER) {
      double k = lua_tonumber(state, -2);
      if (floor(k) == k && k >= 1) {
        if (k > max) {
          max = k;
        }
        lua_pop(state, 1);
        continue;
      }
    }
    lua_pop(state, 2);
    return -1;
  }
  return static_cast<int>(max);
}

absl::StatusOr<Protobuf::ListValue> MetadataMapHelper::loadList(lua_State* state, int length) {
  Protobuf::ListValue list;

  for (int i = 1; i <= length; i++) {
    lua_rawgeti(state, -1, i);
    auto value = MetadataMapHelper::loadValue(state);
    RETURN_IF_NOT_OK_REF(value.status());
    *list.add_values() = std::move(*value);
    lua_pop(state, 1);
  }

  return list;
}

absl::StatusOr<Protobuf::Struct> MetadataMapHelper::loadStruct(lua_State* state) {
  Protobuf::Struct struct_obj;

  lua_pushnil(state);
  while (lua_next(state, -2) != 0) {
    int key_type = lua_type(state, -2);
    if (key_type != LUA_TSTRING) {
      // Leave the Lua stack as lua_next() found it so that the caller can raise the error from a
      // frame that owns nothing.
      lua_pop(state, 2);
      return absl::InvalidArgumentError(
          absl::StrCat("unexpected type ", lua_typename(state, key_type),
                       " in table key (only string keys are supported)"));
    }
    const char* key = lua_tostring(state, -2);
    auto value = MetadataMapHelper::loadValue(state);
    RETURN_IF_NOT_OK_REF(value.status());
    (*struct_obj.mutable_fields())[key] = std::move(*value);
    lua_pop(state, 1);
  }

  return struct_obj;
}

MetadataMapIterator::MetadataMapIterator(MetadataMapWrapper& parent)
    : parent_{parent}, current_{parent.metadata().fields().begin()} {}

absl::StatusOr<int> MetadataMapIterator::luaPairsIterator(lua_State* state) {
  if (current_ == parent_.metadata().fields().end()) {
    parent_.iterator_.reset();
    return 0;
  }

  lua_pushlstring(state, current_->first.data(), current_->first.size());
  MetadataMapHelper::setValue(state, current_->second);

  current_++;
  return 2;
}

const Protobuf::Struct& MetadataMapWrapper::metadata() const {
  if (const auto* borrowed = absl::get_if<const Protobuf::Struct*>(&metadata_)) {
    return **borrowed;
  }
  return absl::get<Protobuf::Struct>(metadata_);
}

absl::StatusOr<int> MetadataMapWrapper::luaGet(lua_State* state) {
  const absl::StatusOr<absl::string_view> key = checkStringOrError(state, 2, "get");
  RETURN_IF_NOT_OK_REF(key.status());
  const auto filter_it = metadata().fields().find(*key);
  if (filter_it == metadata().fields().end()) {
    return 0;
  }

  MetadataMapHelper::setValue(state, filter_it->second);
  return 1;
}

absl::StatusOr<int> MetadataMapWrapper::luaPairs(lua_State* state) {
  if (iterator_.get() != nullptr) {
    return absl::FailedPreconditionError(
        "cannot create a second iterator before completing the first");
  }

  iterator_.reset(MetadataMapIterator::create(state, *this), true);
  lua_pushcclosure(state, MetadataMapIterator::static_luaPairsIterator, 1);
  return 1;
}

absl::StatusOr<int> ParsedX509NameWrapper::luaCommonName(lua_State* state) {
  const std::string& commonName = parsed_name_.commonName_;
  lua_pushlstring(state, commonName.data(), commonName.size());
  return 1;
}

absl::StatusOr<int> ParsedX509NameWrapper::luaOrganizationName(lua_State* state) {
  createLuaTableFromStringList(state, parsed_name_.organizationName_);
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaPeerCertificatePresented(lua_State* state) {
  lua_pushboolean(state, connection_info_.peerCertificatePresented());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaPeerCertificateValidated(lua_State* state) {
  lua_pushboolean(state, connection_info_.peerCertificateValidated());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaUriSanLocalCertificate(lua_State* state) {
  createLuaTableFromStringList(state, connection_info_.uriSanLocalCertificate());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaSha256PeerCertificateDigest(lua_State* state) {
  const std::string& cert_digest = connection_info_.sha256PeerCertificateDigest();
  lua_pushlstring(state, cert_digest.data(), cert_digest.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaSerialNumberPeerCertificate(lua_State* state) {
  const std::string& peer_cert = connection_info_.serialNumberPeerCertificate();
  lua_pushlstring(state, peer_cert.data(), peer_cert.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaIssuerPeerCertificate(lua_State* state) {
  const std::string& peer_cert_serial = connection_info_.issuerPeerCertificate();
  lua_pushlstring(state, peer_cert_serial.data(), peer_cert_serial.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaSha256PeerCertificateIssuerDigest(lua_State* state) {
  const std::string& hash = connection_info_.sha256PeerCertificateIssuerDigest();
  lua_pushlstring(state, hash.data(), hash.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaSerialNumberPeerCertificateIssuer(lua_State* state) {
  const std::string& serial = connection_info_.serialNumberPeerCertificateIssuer();
  lua_pushlstring(state, serial.data(), serial.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaSubjectPeerCertificate(lua_State* state) {
  const std::string& peer_cert_subject = connection_info_.subjectPeerCertificate();
  lua_pushlstring(state, peer_cert_subject.data(), peer_cert_subject.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaParsedSubjectPeerCertificate(lua_State* state) {
  auto parsed_name = connection_info_.parsedSubjectPeerCertificate();
  if (parsed_name.has_value()) {
    if (parsed_subject_peer_certificate_.get() != nullptr) {
      parsed_subject_peer_certificate_.pushStack();
    } else {
      parsed_subject_peer_certificate_.reset(
          ParsedX509NameWrapper::create(state, parsed_name.ref()), true);
    }
  } else {
    lua_pushnil(state);
  }
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaUriSanPeerCertificate(lua_State* state) {
  createLuaTableFromStringList(state, connection_info_.uriSanPeerCertificate());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaSubjectLocalCertificate(lua_State* state) {
  const std::string& subject_local_cert = connection_info_.subjectLocalCertificate();
  lua_pushlstring(state, subject_local_cert.data(), subject_local_cert.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaDnsSansPeerCertificate(lua_State* state) {
  createLuaTableFromStringList(state, connection_info_.dnsSansPeerCertificate());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaDnsSansLocalCertificate(lua_State* state) {
  createLuaTableFromStringList(state, connection_info_.dnsSansLocalCertificate());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaOidsPeerCertificate(lua_State* state) {
  createLuaTableFromStringList(state, connection_info_.oidsPeerCertificate());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaOidsLocalCertificate(lua_State* state) {
  createLuaTableFromStringList(state, connection_info_.oidsLocalCertificate());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaValidFromPeerCertificate(lua_State* state) {
  lua_pushinteger(state, timestampInSeconds(connection_info_.validFromPeerCertificate()));
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaExpirationPeerCertificate(lua_State* state) {
  lua_pushinteger(state, timestampInSeconds(connection_info_.expirationPeerCertificate()));
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaSessionId(lua_State* state) {
  const std::string& session_id = connection_info_.sessionId();
  lua_pushlstring(state, session_id.data(), session_id.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaCiphersuiteId(lua_State* state) {
  const std::string& cipher_suite_id =
      absl::StrCat("0x", Hex::uint16ToHex(connection_info_.ciphersuiteId()));
  lua_pushlstring(state, cipher_suite_id.data(), cipher_suite_id.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaCiphersuiteString(lua_State* state) {
  const absl::string_view cipher_suite = connection_info_.ciphersuiteString();
  lua_pushlstring(state, cipher_suite.data(), cipher_suite.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaUrlEncodedPemEncodedPeerCertificate(lua_State* state) {
  const std::string& peer_cert_pem = connection_info_.urlEncodedPemEncodedPeerCertificate();
  lua_pushlstring(state, peer_cert_pem.data(), peer_cert_pem.size());
  return 1;
}

absl::StatusOr<int>
SslConnectionWrapper::luaUrlEncodedPemEncodedPeerCertificateChain(lua_State* state) {
  const std::string& peer_cert_chain_pem =
      connection_info_.urlEncodedPemEncodedPeerCertificateChain();
  lua_pushlstring(state, peer_cert_chain_pem.data(), peer_cert_chain_pem.size());
  return 1;
}

absl::StatusOr<int> SslConnectionWrapper::luaTlsVersion(lua_State* state) {
  const std::string& tls_version = connection_info_.tlsVersion();
  lua_pushlstring(state, tls_version.data(), tls_version.size());
  return 1;
}

absl::StatusOr<int> ConnectionWrapper::luaSsl(lua_State* state) {
  ENVOY_LOG_MISC(warn, "connection():ssl() is deprecated and will be removed in a future release. "
                       "Use streamInfo():downstreamSslConnection() instead.");

  const auto& ssl = stream_info_.downstreamAddressProvider().sslConnection();
  if (ssl != nullptr) {
    if (ssl_connection_wrapper_.get() != nullptr) {
      ssl_connection_wrapper_.pushStack();
    } else {
      ssl_connection_wrapper_.reset(SslConnectionWrapper::create(state, *ssl), true);
    }
  } else {
    lua_pushnil(state);
  }
  return 1;
}

} // namespace Lua
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
