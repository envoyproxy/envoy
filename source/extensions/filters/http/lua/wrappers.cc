#include "source/extensions/filters/http/lua/wrappers.h"

#include "envoy/registry/registry.h"

#include "source/common/common/logger.h"
#include "source/common/config/metadata.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/stats/utility.h"
#include "source/extensions/filters/common/lua/protobuf_converter.h"
#include "source/extensions/filters/common/lua/wrappers.h"
#include "source/extensions/http/header_formatters/preserve_case/preserve_case_formatter.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Lua {

HeaderMapIterator::HeaderMapIterator(HeaderMapWrapper& parent) : parent_(parent) {
  entries_.reserve(parent_.headers_.size());
  parent_.headers_.iterate(
      [this](const Envoy::Http::HeaderEntry& header) -> Envoy::Http::HeaderMap::Iterate {
        entries_.push_back(&header);
        return Envoy::Http::HeaderMap::Iterate::Continue;
      });
}

absl::StatusOr<int> HeaderMapIterator::luaPairsIterator(lua_State* state) {
  if (current_ == entries_.size()) {
    parent_.iterator_.reset();
    return 0;
  } else {
    const absl::string_view key_view(entries_[current_]->key().getStringView());
    lua_pushlstring(state, key_view.data(), key_view.size());
    const absl::string_view value_view(entries_[current_]->value().getStringView());
    lua_pushlstring(state, value_view.data(), value_view.size());
    current_++;
    return 2;
  }
}

absl::StatusOr<int> HeaderMapWrapper::luaAdd(lua_State* state) {
  RETURN_IF_NOT_OK(checkModifiable());

  const absl::StatusOr<absl::string_view> key =
      Filters::Common::Lua::checkStringOrError(state, 2, "add");
  RETURN_IF_NOT_OK_REF(key.status());
  const absl::StatusOr<absl::string_view> value =
      Filters::Common::Lua::checkStringOrError(state, 3, "add");
  RETURN_IF_NOT_OK_REF(value.status());
  headers_.addCopy(Envoy::Http::LowerCaseString(*key), *value);
  return 0;
}

absl::StatusOr<int> HeaderMapWrapper::luaGet(lua_State* state) {
  const absl::StatusOr<absl::string_view> key =
      Filters::Common::Lua::checkStringOrError(state, 2, "get");
  RETURN_IF_NOT_OK_REF(key.status());
  const Envoy::Http::HeaderUtility::GetAllOfHeaderAsStringResult value =
      Envoy::Http::HeaderUtility::getAllOfHeaderAsString(headers_,
                                                         Envoy::Http::LowerCaseString(*key));
  if (value.result().has_value()) {
    lua_pushlstring(state, value.result().value().data(), value.result().value().size());
    return 1;
  } else {
    return 0;
  }
}

absl::StatusOr<int> HeaderMapWrapper::luaGetAtIndex(lua_State* state) {
  const absl::StatusOr<absl::string_view> key =
      Filters::Common::Lua::checkStringOrError(state, 2, "getAtIndex");
  RETURN_IF_NOT_OK_REF(key.status());
  const absl::StatusOr<lua_Number> index_arg =
      Filters::Common::Lua::checkNumberOrError(state, 3, "getAtIndex");
  RETURN_IF_NOT_OK_REF(index_arg.status());
  const int index = static_cast<int>(*index_arg);
  const Envoy::Http::HeaderMap::GetResult header_value =
      headers_.get(Envoy::Http::LowerCaseString(*key));
  if (index >= 0 && header_value.size() > static_cast<uint64_t>(index)) {
    absl::string_view value = header_value[index]->value().getStringView();
    lua_pushlstring(state, value.data(), value.size());
    return 1;
  }
  return 0;
}

absl::StatusOr<int> HeaderMapWrapper::luaGetNumValues(lua_State* state) {
  const absl::StatusOr<absl::string_view> key =
      Filters::Common::Lua::checkStringOrError(state, 2, "getNumValues");
  RETURN_IF_NOT_OK_REF(key.status());
  const Envoy::Http::HeaderMap::GetResult header_value =
      headers_.get(Envoy::Http::LowerCaseString(*key));
  lua_pushnumber(state, header_value.size());
  return 1;
}

absl::StatusOr<int> HeaderMapWrapper::luaPairs(lua_State* state) {
  if (iterator_.get() != nullptr) {
    return absl::FailedPreconditionError(
        "cannot create a second iterator before completing the first");
  }

  // The way iteration works is we create an iteration wrapper that snaps pointers to all of
  // the headers. We don't allow modification while an iterator is active. This means that
  // currently if a script breaks out of iteration, further modifications will not be possible
  // because we don't know if they may resume iteration in the future and it isn't safe. There
  // are potentially better ways of handling this but due to GC of the iterator it's very
  // difficult to control safety without tracking every allocated iterator and invalidating them
  // if the map is modified.
  iterator_.reset(HeaderMapIterator::create(state, *this), true);
  lua_pushcclosure(state, HeaderMapIterator::static_luaPairsIterator, 1);
  return 1;
}

absl::StatusOr<int> HeaderMapWrapper::luaReplace(lua_State* state) {
  RETURN_IF_NOT_OK(checkModifiable());

  const absl::StatusOr<absl::string_view> key =
      Filters::Common::Lua::checkStringOrError(state, 2, "replace");
  RETURN_IF_NOT_OK_REF(key.status());
  const absl::StatusOr<absl::string_view> value =
      Filters::Common::Lua::checkStringOrError(state, 3, "replace");
  RETURN_IF_NOT_OK_REF(value.status());
  const Envoy::Http::LowerCaseString lower_key(*key);

  headers_.setCopy(lower_key, *value);

  return 0;
}

absl::StatusOr<int> HeaderMapWrapper::luaRemove(lua_State* state) {
  RETURN_IF_NOT_OK(checkModifiable());

  const absl::StatusOr<absl::string_view> key =
      Filters::Common::Lua::checkStringOrError(state, 2, "remove");
  RETURN_IF_NOT_OK_REF(key.status());
  headers_.remove(Envoy::Http::LowerCaseString(*key));
  return 0;
}

absl::Status HeaderMapWrapper::checkModifiable() {
  if (iterator_.get() != nullptr) {
    return absl::FailedPreconditionError("header map cannot be modified while iterating");
  }

  if (!cb_()) {
    return absl::FailedPreconditionError("header map can no longer be modified");
  }

  return absl::OkStatus();
}

absl::StatusOr<int> HeaderMapWrapper::luaSetHttp1ReasonPhrase(lua_State* state) {
  RETURN_IF_NOT_OK(checkModifiable());

  const absl::StatusOr<absl::string_view> phrase =
      Filters::Common::Lua::checkStringOrError(state, 2, "setHttp1ReasonPhrase");
  RETURN_IF_NOT_OK_REF(phrase.status());

  Envoy::Http::StatefulHeaderKeyFormatterOptRef formatter(headers_.formatter());

  if (!formatter.has_value()) {
    using envoy::extensions::http::header_formatters::preserve_case::v3::
        PreserveCaseFormatterConfig;
    using Envoy::Http::ResponseHeaderMapImpl;
    using Envoy::Http::StatefulHeaderKeyFormatter;
    using Http::HeaderFormatters::PreserveCase::PreserveCaseHeaderFormatter;

    // Casting here to make sure the call is in the right (response) context
    ResponseHeaderMapImpl* map = dynamic_cast<ResponseHeaderMapImpl*>(&headers_);
    if (map) {
      std::unique_ptr<StatefulHeaderKeyFormatter> fmt =
          std::make_unique<PreserveCaseHeaderFormatter>(true, PreserveCaseFormatterConfig::DEFAULT);
      fmt->setReasonPhrase(*phrase);
      map->setFormatter(std::move(fmt));
    }
  } else {
    formatter->setReasonPhrase(*phrase);
  }

  return 0;
}

absl::StatusOr<int> StreamInfoWrapper::luaProtocol(lua_State* state) {
  // Upstream HTTP filters receive the per-attempt UpstreamRequest::streamInfo(), whose protocol()
  // is unset until onPoolReady() and then records the upstream connection protocol. Prefer
  // parentStreamInfo() (the downstream StreamInfo) when present so streamInfo():protocol()
  // consistently returns the downstream request protocol without racing onPoolReady().
  const std::optional<Envoy::Http::Protocol> protocol =
      (stream_info_.parentStreamInfo().has_value() &&
       stream_info_.parentStreamInfo()->protocol().has_value())
          ? stream_info_.parentStreamInfo()->protocol()
          : stream_info_.protocol();
  const std::string& protocol_str = Envoy::Http::Utility::getProtocolString(protocol.value());
  lua_pushlstring(state, protocol_str.data(), protocol_str.size());
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaDynamicMetadata(lua_State* state) {
  if (dynamic_metadata_wrapper_.get() != nullptr) {
    dynamic_metadata_wrapper_.pushStack();
  } else {
    dynamic_metadata_wrapper_.reset(DynamicMetadataMapWrapper::create(state, *this), true);
  }
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaDynamicTypedMetadata(lua_State* state) {
  // Get the typed metadata from the stream's metadata
  const auto& typed_metadata = stream_info_.dynamicMetadata().typed_filter_metadata();
  return Filters::Common::Lua::ProtobufConverterUtils::processDynamicTypedMetadataFromLuaCall(
      state, typed_metadata, "dynamicTypedMetadata");
}

absl::StatusOr<int> StreamInfoWrapper::luaFilterState(lua_State* state) {
  if (filter_state_wrapper_.get() != nullptr) {
    filter_state_wrapper_.pushStack();
  } else {
    filter_state_wrapper_.reset(FilterStateWrapper::create(state, *this), true);
  }
  return 1;
}

absl::StatusOr<int> ConnectionStreamInfoWrapper::luaConnectionDynamicMetadata(lua_State* state) {
  if (connection_dynamic_metadata_wrapper_.get() != nullptr) {
    connection_dynamic_metadata_wrapper_.pushStack();
  } else {
    connection_dynamic_metadata_wrapper_.reset(
        ConnectionDynamicMetadataMapWrapper::create(state, *this), true);
  }
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaDownstreamSslConnection(lua_State* state) {
  const auto& ssl = stream_info_.downstreamAddressProvider().sslConnection();
  if (ssl != nullptr) {
    if (downstream_ssl_connection_.get() != nullptr) {
      downstream_ssl_connection_.pushStack();
    } else {
      downstream_ssl_connection_.reset(
          Filters::Common::Lua::SslConnectionWrapper::create(state, *ssl), true);
    }
  } else {
    lua_pushnil(state);
  }
  return 1;
}

absl::StatusOr<int>
ConnectionStreamInfoWrapper::luaConnectionDynamicTypedMetadata(lua_State* state) {
  // Get the typed metadata from the connection's metadata
  const auto& typed_metadata = connection_stream_info_.dynamicMetadata().typed_filter_metadata();
  return Filters::Common::Lua::ProtobufConverterUtils::processDynamicTypedMetadataFromLuaCall(
      state, typed_metadata, "dynamicTypedMetadata");
}

absl::StatusOr<int> StreamInfoWrapper::luaDownstreamLocalAddress(lua_State* state) {
  const std::string& local_address =
      stream_info_.downstreamAddressProvider().localAddress()->asString();
  lua_pushlstring(state, local_address.data(), local_address.size());
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaDownstreamDirectLocalAddress(lua_State* state) {
  const std::string& local_address =
      stream_info_.downstreamAddressProvider().directLocalAddress()->asString();
  lua_pushlstring(state, local_address.data(), local_address.size());
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaDownstreamDirectRemoteAddress(lua_State* state) {
  const std::string& direct_remote_address =
      stream_info_.downstreamAddressProvider().directRemoteAddress()->asString();
  lua_pushlstring(state, direct_remote_address.data(), direct_remote_address.size());
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaDownstreamRemoteAddress(lua_State* state) {
  const std::string& remote_address =
      stream_info_.downstreamAddressProvider().remoteAddress()->asString();
  lua_pushlstring(state, remote_address.data(), remote_address.size());
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaRequestedServerName(lua_State* state) {
  absl::string_view requested_serve_name =
      stream_info_.downstreamAddressProvider().requestedServerName();
  lua_pushlstring(state, requested_serve_name.data(), requested_serve_name.size());
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaRouteName(lua_State* state) {
  const std::string& route_name = stream_info_.getRouteName();
  lua_pushlstring(state, route_name.data(), route_name.length());
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaVirtualClusterName(lua_State* state) {
  const std::optional<std::string>& name = stream_info_.virtualClusterName();
  if (name.has_value()) {
    const std::string& virtual_cluster_name = name.value();
    lua_pushlstring(state, virtual_cluster_name.data(), virtual_cluster_name.length());
  } else {
    lua_pushlstring(state, "", 0);
  }
  return 1;
}

absl::StatusOr<int> StreamInfoWrapper::luaDrainConnectionUponCompletion(lua_State* state) {
  UNREFERENCED_PARAMETER(state);
  stream_info_.setShouldDrainConnectionUponCompletion(true);
  return 0;
}

DynamicMetadataMapIterator::DynamicMetadataMapIterator(DynamicMetadataMapWrapper& parent)
    : parent_{parent}, current_{parent_.streamInfo().dynamicMetadata().filter_metadata().begin()} {}

StreamInfo::StreamInfo& DynamicMetadataMapWrapper::streamInfo() { return parent_.stream_info_; }

ConnectionDynamicMetadataMapIterator::ConnectionDynamicMetadataMapIterator(
    ConnectionDynamicMetadataMapWrapper& parent)
    : parent_{parent}, current_{parent_.streamInfo().dynamicMetadata().filter_metadata().begin()} {}

const StreamInfo::StreamInfo& ConnectionDynamicMetadataMapWrapper::streamInfo() {
  return parent_.connection_stream_info_;
}

absl::StatusOr<int> DynamicMetadataMapIterator::luaPairsIterator(lua_State* state) {
  if (current_ == parent_.streamInfo().dynamicMetadata().filter_metadata().end()) {
    parent_.iterator_.reset();
    return 0;
  }

  lua_pushlstring(state, current_->first.data(), current_->first.size());
  Filters::Common::Lua::MetadataMapHelper::createTable(state, current_->second.fields());

  current_++;
  return 2;
}

absl::StatusOr<int>
ConnectionDynamicMetadataMapIterator::luaConnectionDynamicMetadataPairsIterator(lua_State* state) {
  if (current_ == parent_.streamInfo().dynamicMetadata().filter_metadata().end()) {
    parent_.iterator_.reset();
    return 0;
  }

  lua_pushlstring(state, current_->first.data(), current_->first.size());
  Filters::Common::Lua::MetadataMapHelper::createTable(state, current_->second.fields());

  current_++;
  return 2;
}

absl::StatusOr<int> DynamicMetadataMapWrapper::luaGet(lua_State* state) {
  const absl::StatusOr<absl::string_view> filter_name =
      Filters::Common::Lua::checkStringOrError(state, 2, "get");
  RETURN_IF_NOT_OK_REF(filter_name.status());
  const auto& metadata = streamInfo().dynamicMetadata().filter_metadata();
  const auto filter_it = metadata.find(std::string(*filter_name));
  if (filter_it == metadata.end()) {
    return 0;
  }

  Filters::Common::Lua::MetadataMapHelper::createTable(state, filter_it->second.fields());
  return 1;
}

absl::StatusOr<int> DynamicMetadataMapWrapper::luaSet(lua_State* state) {
  if (iterator_.get() != nullptr) {
    return absl::FailedPreconditionError("dynamic metadata map cannot be modified while iterating");
  }

  const absl::StatusOr<absl::string_view> filter_name =
      Filters::Common::Lua::checkStringOrError(state, 2, "set");
  RETURN_IF_NOT_OK_REF(filter_name.status());
  const absl::StatusOr<absl::string_view> key =
      Filters::Common::Lua::checkStringOrError(state, 3, "set");
  RETURN_IF_NOT_OK_REF(key.status());

  // MetadataMapHelper::loadValue will convert the value on top of the Lua stack,
  // so push a copy of the 3rd arg ("value") to the top.
  lua_pushvalue(state, 4);

  // Load the value before touching the metadata map: loadValue() fails on a type it cannot
  // convert, and a map reached first would keep an empty struct for a set that never happened.
  // Writing the field in place avoids setDynamicMetadata()'s Struct merge, which copies once per
  // field of the value.
  auto loaded = Filters::Common::Lua::MetadataMapHelper::loadValue(state);
  RETURN_IF_NOT_OK_REF(loaded.status());
  Config::Metadata::mutableMetadataValue(streamInfo().dynamicMetadata(), *filter_name, *key) =
      std::move(*loaded);

  // Pop the copy of the metadata value from the stack.
  lua_pop(state, 1);
  return 0;
}

absl::StatusOr<int> DynamicMetadataMapWrapper::luaPairs(lua_State* state) {
  if (iterator_.get() != nullptr) {
    return absl::FailedPreconditionError(
        "cannot create a second iterator before completing the first");
  }

  iterator_.reset(DynamicMetadataMapIterator::create(state, *this), true);
  lua_pushcclosure(state, DynamicMetadataMapIterator::static_luaPairsIterator, 1);
  return 1;
}

absl::StatusOr<int>
ConnectionDynamicMetadataMapWrapper::luaConnectionDynamicMetadataGet(lua_State* state) {
  const absl::StatusOr<absl::string_view> filter_name =
      Filters::Common::Lua::checkStringOrError(state, 2, "get");
  RETURN_IF_NOT_OK_REF(filter_name.status());
  const auto& metadata = streamInfo().dynamicMetadata().filter_metadata();
  const auto filter_it = metadata.find(std::string(*filter_name));
  if (filter_it == metadata.end()) {
    return 0;
  }

  Filters::Common::Lua::MetadataMapHelper::createTable(state, filter_it->second.fields());
  return 1;
}

absl::StatusOr<int>
ConnectionDynamicMetadataMapWrapper::luaConnectionDynamicMetadataPairs(lua_State* state) {
  if (iterator_.get() != nullptr) {
    return absl::FailedPreconditionError(
        "cannot create a second iterator before completing the first");
  }

  iterator_.reset(ConnectionDynamicMetadataMapIterator::create(state, *this), true);
  lua_pushcclosure(
      state, ConnectionDynamicMetadataMapIterator::static_luaConnectionDynamicMetadataPairsIterator,
      1);
  return 1;
}

absl::StatusOr<int> PublicKeyWrapper::luaGet(lua_State* state) {
  if (public_key_.empty()) {
    lua_pushnil(state);
  } else {
    lua_pushlstring(state, public_key_.data(), public_key_.size());
  }
  return 1;
}

StreamInfo::StreamInfo& FilterStateWrapper::streamInfo() { return parent_.stream_info_; }

absl::StatusOr<int> FilterStateWrapper::luaGet(lua_State* state) {
  const absl::StatusOr<absl::string_view> object_name =
      Filters::Common::Lua::checkStringOrError(state, 2, "get");
  RETURN_IF_NOT_OK_REF(object_name.status());
  const absl::StatusOr<std::optional<absl::string_view>> field_name =
      Filters::Common::Lua::optStringOrError(state, 3, "get");
  RETURN_IF_NOT_OK_REF(field_name.status());

  const StreamInfo::FilterStateSharedPtr filter_state = streamInfo().filterState();

  // Check if filter state exists.
  if (filter_state == nullptr) {
    return 0; // Return nil if filter state is null.
  }

  // Get the filter state object by name.
  const StreamInfo::FilterState::Object* object =
      filter_state->getDataReadOnlyGeneric(*object_name);
  if (object == nullptr) {
    return 0; // Return nil if object not found.
  }

  // Handle the optional third parameter for field access.
  if (field_name->has_value()) {
    if (object->hasFieldSupport()) {
      auto field_value = object->getField(**field_name);

      // Convert the field value to the appropriate Lua type.
      if (absl::holds_alternative<absl::string_view>(field_value)) {
        const auto& str_value = absl::get<absl::string_view>(field_value);
        lua_pushlstring(state, str_value.data(), str_value.size());
        return 1;
      }

      if (absl::holds_alternative<int64_t>(field_value)) {
        lua_pushnumber(state, absl::get<int64_t>(field_value));
        return 1;
      }

      // Return nil if field is not found.
      return 0;
    }

    // Object doesn't support field access, return nil.
    return 0;
  }

  std::optional<std::string> string_value = object->serializeAsString();
  if (string_value.has_value()) {
    const std::string& value = string_value.value();

    // Return the filter state value as a string.
    lua_pushlstring(state, value.data(), value.size());
    return 1;
  }

  // If string serialization is not supported, return nil.
  return 0;
}

absl::StatusOr<int> FilterStateWrapper::luaSet(lua_State* state) {
  const absl::StatusOr<absl::string_view> object_key =
      Filters::Common::Lua::checkStringOrError(state, 2, "set");
  RETURN_IF_NOT_OK_REF(object_key.status());
  const absl::StatusOr<absl::string_view> factory_key =
      Filters::Common::Lua::checkStringOrError(state, 3, "set");
  RETURN_IF_NOT_OK_REF(factory_key.status());
  const absl::StatusOr<absl::string_view> payload =
      Filters::Common::Lua::checkStringOrError(state, 4, "set");
  RETURN_IF_NOT_OK_REF(payload.status());

  const auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(*factory_key);
  if (factory == nullptr) {
    return absl::InvalidArgumentError(
        absl::StrCat("'", *factory_key, "' does not have an object factory"));
  }

  auto object = factory->createFromBytes(*payload);
  if (object == nullptr) {
    return absl::InvalidArgumentError(
        absl::StrCat("failed to create an object '", *object_key, "' from value '", *payload, "'"));
  }

  streamInfo().filterState()->setData(*object_key, std::move(object),
                                      StreamInfo::FilterState::LifeSpan::FilterChain,
                                      StreamInfo::StreamSharingMayImpactPooling::None);
  return 0;
}

const Protobuf::Struct& VirtualHostWrapper::getMetadata() const {
  const auto virtual_host = stream_info_.virtualHost();
  if (!virtual_host) {
    return Protobuf::Struct::default_instance();
  }

  const auto& metadata = virtual_host->metadata();
  auto filter_it = metadata.filter_metadata().find(filter_config_name_);

  if (filter_it != metadata.filter_metadata().end()) {
    return filter_it->second;
  }

  return Protobuf::Struct::default_instance();
}

absl::StatusOr<int> VirtualHostWrapper::luaMetadata(lua_State* state) {
  if (metadata_wrapper_.get() != nullptr) {
    metadata_wrapper_.pushStack();
  } else {
    metadata_wrapper_.reset(Filters::Common::Lua::MetadataMapWrapper::create(state, getMetadata()),
                            true);
  }
  return 1;
}

const Protobuf::Struct& RouteWrapper::getMetadata(absl::string_view ns) const {
  const auto route = stream_info_.route();
  if (!route) {
    return Protobuf::Struct::default_instance();
  }

  const auto& metadata = route->metadata();
  auto filter_it = metadata.filter_metadata().find(ns.empty() ? filter_config_name_ : ns);

  if (filter_it != metadata.filter_metadata().end()) {
    return filter_it->second;
  }

  return Protobuf::Struct::default_instance();
}

absl::StatusOr<int> RouteWrapper::luaMetadata(lua_State* state) {
  const absl::StatusOr<std::optional<absl::string_view>> ns_arg =
      Filters::Common::Lua::optStringOrError(state, 2, "metadata");
  RETURN_IF_NOT_OK_REF(ns_arg.status());
  const absl::string_view ns = ns_arg->value_or(absl::string_view());
  if (auto it = metadata_wrappers_.find(ns); it != metadata_wrappers_.end()) {
    it->second.pushStack();
  } else {
    const auto wrapper = Filters::Common::Lua::MetadataMapWrapper::create(state, getMetadata(ns));
    metadata_wrappers_[ns].reset(wrapper, true);
  }
  return 1;
}

absl::StatusOr<int> CounterWrapper::luaInc(lua_State*) {
  counter().inc();
  return 0;
}

absl::StatusOr<int> CounterWrapper::luaAdd(lua_State* state) {
  const absl::StatusOr<lua_Integer> amount =
      Filters::Common::Lua::checkIntegerOrError(state, 2, "add");
  RETURN_IF_NOT_OK_REF(amount.status());
  if (*amount < 0) {
    return absl::InvalidArgumentError("counter add amount must be non-negative");
  }
  counter().add(static_cast<uint64_t>(*amount));
  return 0;
}

absl::StatusOr<int> CounterWrapper::luaValue(lua_State* state) {
  lua_pushnumber(state, static_cast<lua_Number>(counter().value()));
  return 1;
}

absl::StatusOr<int> GaugeWrapper::luaInc(lua_State*) {
  gauge().inc();
  return 0;
}

absl::StatusOr<int> GaugeWrapper::luaDec(lua_State*) {
  gauge().dec();
  return 0;
}

absl::StatusOr<int> GaugeWrapper::luaAdd(lua_State* state) {
  const absl::StatusOr<lua_Integer> amount =
      Filters::Common::Lua::checkIntegerOrError(state, 2, "add");
  RETURN_IF_NOT_OK_REF(amount.status());
  if (*amount < 0) {
    return absl::InvalidArgumentError("gauge add amount must be non-negative");
  }
  gauge().add(static_cast<uint64_t>(*amount));
  return 0;
}

absl::StatusOr<int> GaugeWrapper::luaSub(lua_State* state) {
  const absl::StatusOr<lua_Integer> amount =
      Filters::Common::Lua::checkIntegerOrError(state, 2, "sub");
  RETURN_IF_NOT_OK_REF(amount.status());
  if (*amount < 0) {
    return absl::InvalidArgumentError("gauge sub amount must be non-negative");
  }
  gauge().sub(static_cast<uint64_t>(*amount));
  return 0;
}

absl::StatusOr<int> GaugeWrapper::luaSet(lua_State* state) {
  const absl::StatusOr<lua_Integer> value =
      Filters::Common::Lua::checkIntegerOrError(state, 2, "set");
  RETURN_IF_NOT_OK_REF(value.status());
  if (*value < 0) {
    return absl::InvalidArgumentError("gauge set value must be non-negative");
  }
  gauge().set(static_cast<uint64_t>(*value));
  return 0;
}

absl::StatusOr<int> GaugeWrapper::luaValue(lua_State* state) {
  lua_pushnumber(state, static_cast<lua_Number>(gauge().value()));
  return 1;
}

absl::StatusOr<int> HistogramWrapper::luaRecordValue(lua_State* state) {
  const absl::StatusOr<lua_Integer> value =
      Filters::Common::Lua::checkIntegerOrError(state, 2, "recordValue");
  RETURN_IF_NOT_OK_REF(value.status());
  if (*value < 0) {
    return absl::InvalidArgumentError("histogram value must be non-negative");
  }
  histogram().recordValue(static_cast<uint64_t>(*value));
  return 0;
}

absl::StatusOr<int> StatsScopeWrapper::luaCounter(lua_State* state) {
  const absl::StatusOr<absl::string_view> name =
      Filters::Common::Lua::checkStringOrError(state, 2, "counter");
  RETURN_IF_NOT_OK_REF(name.status());
  CounterWrapper::create(state, scope_, std::string(*name));
  return 1;
}

absl::StatusOr<int> StatsScopeWrapper::luaGauge(lua_State* state) {
  const absl::StatusOr<absl::string_view> name =
      Filters::Common::Lua::checkStringOrError(state, 2, "gauge");
  RETURN_IF_NOT_OK_REF(name.status());
  GaugeWrapper::create(state, scope_, std::string(*name));
  return 1;
}

absl::StatusOr<int> StatsScopeWrapper::luaHistogram(lua_State* state) {
  const absl::StatusOr<absl::string_view> name =
      Filters::Common::Lua::checkStringOrError(state, 2, "histogram");
  RETURN_IF_NOT_OK_REF(name.status());
  const absl::StatusOr<std::optional<absl::string_view>> unit_arg =
      Filters::Common::Lua::optStringOrError(state, 3, "histogram");
  RETURN_IF_NOT_OK_REF(unit_arg.status());

  // Parse optional unit parameter (default: Unspecified).
  Stats::Histogram::Unit unit = Stats::Histogram::Unit::Unspecified;
  if (unit_arg->has_value()) {
    const absl::string_view unit_str = **unit_arg;
    if (unit_str == "ms" || unit_str == "milliseconds") {
      unit = Stats::Histogram::Unit::Milliseconds;
    } else if (unit_str == "bytes") {
      unit = Stats::Histogram::Unit::Bytes;
    } else if (unit_str == "microseconds") {
      unit = Stats::Histogram::Unit::Microseconds;
    } else if (unit_str == "nanoseconds") {
      unit = Stats::Histogram::Unit::Nanoseconds;
    } else if (unit_str == "unspecified") {
      unit = Stats::Histogram::Unit::Unspecified;
    } else {
      return absl::InvalidArgumentError(
          absl::StrCat("invalid histogram unit '", unit_str,
                       "', expected 'ms', 'milliseconds', 'microseconds', 'nanoseconds', "
                       "'bytes', or 'unspecified'"));
    }
  }

  HistogramWrapper::create(state, scope_, std::string(*name), unit);
  return 1;
}

} // namespace Lua
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
