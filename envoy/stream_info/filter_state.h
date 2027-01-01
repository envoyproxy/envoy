#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "envoy/common/pure.h"
#include "envoy/config/typed_config.h"

#include "source/common/common/assert.h"
#include "source/common/common/fmt.h"
#include "source/common/common/utility.h"
#include "source/common/protobuf/protobuf.h"

#include "absl/strings/string_view.h"

namespace Envoy {

// Forward declarations of canonical FilterState::Object subclasses bound to FilterStateIndex
// entries below. Forward-declaring here avoids pulling subsystem headers into this low-level
// interface header; callers of the typed indexed accessors include the concrete header they use.
#ifdef ENVOY_ENABLE_EXECUTION_CONTEXT
class ExecutionContext;
#endif

namespace Http {
class LocalReplyOwnerObject;
} // namespace Http

namespace Network {
class DownstreamNetworkNamespace;
class UpstreamServerName;
class UpstreamSocketOptionsFilterState;
class UpstreamSubjectAltNames;
} // namespace Network

namespace Router {
class OriginalConnectPort;
} // namespace Router

namespace StreamInfo {

class FilterState;
class FilterStateImpl;

using FilterStateSharedPtr = std::shared_ptr<FilterState>;

// Objects stored in the filter state can optionally be shared between the
// upstream and downstream filter state. Note that sharing happens at the
// connection level and in some cases may significantly reduce performance by
// preventing pooling of multiple downstream requests to a single
// upstream connection.
enum class StreamSharingMayImpactPooling {
  // None implies the object is exclusive to the stream.
  None,

  // Mark a filter state object as shared with the upstream connection.
  // Shared filter state objects are copied by reference from the downstream
  // requests and connections to the upstream connection filter state. When
  // upstream connections are re-used between streams, the downstream objects
  // are captured for the first, initiating stream. To force distinct
  // upstream connections, the shared filter state object must implement the
  // hashing interface. Shared objects with distinct hashes will use distinct
  // upstream connections. Note that this affects connection pooling,
  // preventing any re-use of the upstream connections in the worst case.
  SharedWithUpstreamConnection,

  // Same as SharedWithUpstreamConnection, except that the filter state is
  // not transitively shared. The filter state is imported into the upstream
  // connection filter state as exclusive to the upstream connection.
  SharedWithUpstreamConnectionOnce,
};

#ifdef ENVOY_ENABLE_EXECUTION_CONTEXT
#define ENVOY_EXECUTION_CONTEXT_KEY_X(X)                                                           \
  X(ConnectionExecutionContext, "envoy.network.connection_execution_context",                      \
    ::Envoy::ExecutionContext)
#else
#define ENVOY_EXECUTION_CONTEXT_KEY_X(X)
#endif

#define FOR_EACH_FILTER_STATE_INDEX(X)                                                             \
  X(LocalReplyOwner, "envoy.filters.network.http_connection_manager.local_reply_owner",            \
    ::Envoy::Http::LocalReplyOwnerObject)                                                          \
  X(UpstreamServerName, "envoy.network.upstream_server_name",                                      \
    ::Envoy::Network::UpstreamServerName)                                                          \
  X(UpstreamSocketOptions, "envoy.network.upstream_socket_options",                                \
    ::Envoy::Network::UpstreamSocketOptionsFilterState)                                            \
  X(UpstreamSubjectAltNames, "envoy.network.upstream_subject_alt_names",                           \
    ::Envoy::Network::UpstreamSubjectAltNames)                                                     \
  X(NetworkNamespace, "envoy.network.network_namespace",                                           \
    ::Envoy::Network::DownstreamNetworkNamespace)                                                  \
  X(OriginalConnectPort, "envoy.router.original_connect_port",                                     \
    ::Envoy::Router::OriginalConnectPort)                                                          \
  ENVOY_EXECUTION_CONTEXT_KEY_X(X)

enum class FilterStateIndex : uint32_t {
#define GENERATE_INDEX_ENUM(enum_val, string_val, obj_type) enum_val,
  FOR_EACH_FILTER_STATE_INDEX(GENERATE_INDEX_ENUM)
#undef GENERATE_INDEX_ENUM
};

constexpr size_t FilterStateIndexCount = 0
#define GENERATE_COUNT(enum_val, string_val, obj_type) +1
    FOR_EACH_FILTER_STATE_INDEX(GENERATE_COUNT)
#undef GENERATE_COUNT
    ;

/**
 * Maps each FilterStateIndex to its canonical FilterState::Object subclass.
 * Any bound type must inherit non-virtually from FilterState::Object so that slots written via
 * compile-time setIndexedData<Index>() and marked canonical can safely downcast via static_cast,
 * while unmarked slots fall back to dynamic_cast.
 */
template <FilterStateIndex Index> struct FilterStateIndexTraits;
#define GENERATE_INDEX_TRAITS(enum_val, string_val, obj_type)                                      \
  template <> struct FilterStateIndexTraits<FilterStateIndex::enum_val> {                          \
    using Type = obj_type;                                                                         \
  };
FOR_EACH_FILTER_STATE_INDEX(GENERATE_INDEX_TRAITS)
#undef GENERATE_INDEX_TRAITS

template <FilterStateIndex Index>
using IndexedFilterStateType = typename FilterStateIndexTraits<Index>::Type;

/**
 * FilterState represents dynamically generated information regarding a stream (TCP or HTTP level)
 * or a connection by various filters in Envoy. FilterState can be write-once or write-many.
 */
class FilterState {
public:
  // Objects stored in the FilterState may have different life span. Life span is what controls
  // how long an object stored in FilterState lives. Implementation of this interface actually
  // stores objects in a (reverse) tree manner - multiple FilterStateImpl with shorter life span may
  // share the same FilterStateImpl as parent, which may recursively share parent with other
  // FilterStateImpl at the same life span. This interface is supposed to be accessed at the leaf
  // level (FilterChain) for objects with any desired longer life span.
  //
  // - FilterChain has the shortest life span, which is as long as the filter chain lives.
  //
  // - Request is longer than FilterChain. When internal redirect is enabled, one
  //   downstream request may create multiple filter chains. Request allows an object to
  //   survive across filter chains for bookkeeping needs. This is not used for the upstream case.
  //
  // - Connection makes an object survive the entire duration of a connection.
  //   Any stream within this connection can see the same object.
  //
  // Note that order matters in this enum because it's assumed that life span grows as enum number
  // grows.
  //
  // Note that for more accurate book-keeping it is recommended to subscribe to
  // the stream callbacks instead of relying on the destruction of the filter
  // state.
  //
  // As a special case, objects that are marked as shared with the upstream
  // become bound to the upstream connection life span in addition to the
  // original stream life span. That means, for example, that a shared request
  // span object may outlive the original request when it is shared, because it
  // may be captured by an upstream connection for the original downstream
  // request, which remains open after the downstream request completes.
  enum LifeSpan { FilterChain, Request, Connection, TopSpan = Connection };

  class Object {
  public:
    using FieldType = absl::variant<absl::monostate, absl::string_view, int64_t>;

    virtual ~Object() = default;

    /**
     * @return Protobuf::MessagePtr an unique pointer to the proto serialization of the filter
     * state. If returned message type is Protobuf::Any it will be directly used in protobuf
     * logging. nullptr if the filter state cannot be serialized or serialization is not supported.
     */
    virtual ProtobufTypes::MessagePtr serializeAsProto() const { return nullptr; }

    /**
     * @return std::optional<std::string> a optional string to the serialization of the filter
     * state. No value if the filter state cannot be serialized or serialization is not supported.
     * This method can be used to get an unstructured serialization result.
     */
    virtual std::optional<std::string> serializeAsString() const { return std::nullopt; }

    /**
     * @return bool true if the object supports field access. False if the object does not support
     * field access. Default implementation returns false.
     */
    virtual bool hasFieldSupport() const { return false; }

    /**
     * @return FieldType a single state property or field value for a name.
     */
    virtual FieldType getField(absl::string_view) const { return absl::monostate{}; }
  };

  /**
   * Generic factory for filter state objects. The factory registry uses the
   * object data name as the index for the object factory. This factory should be used by the
   * dynamic extensions that cannot use the object constructors directly.
   */
  class ObjectFactory : public Config::UntypedFactory {
  public:
    // Config::UntypedFactory
    std::string category() const override { return "filter_state.object"; }

    /**
     * @return std::unique_ptr<Object> from the serialized object data or nullptr if the input
     * is malformed.
     */
    virtual std::unique_ptr<Object> createFromBytes(absl::string_view data) const PURE;
  };

  struct FilterObject {
    std::shared_ptr<Object> data_;
    StreamSharingMayImpactPooling stream_sharing_{StreamSharingMayImpactPooling::None};
    std::string name_;
  };

  using Objects = std::vector<FilterObject>;
  using ObjectsPtr = std::unique_ptr<Objects>;

  virtual ~FilterState() = default;

  /**
   * @param data_name the name of the data being set.
   * @param data an owning pointer to the data to be stored.
   * @param life_span indicates the life span of the object: bound to the filter chain, a
   * request, or a connection.
   *
   * Note that it is an error to call setData() twice with the same data_name, but different
   * life_span.
   */
  virtual void
  setData(absl::string_view data_name, std::shared_ptr<Object> data,
          LifeSpan life_span = LifeSpan::FilterChain,
          StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) PURE;

  /**
   * Removes any stored object for @p data_name at @p life_span (or at this instance if
   * @p life_span <= lifeSpan(), matching setData() placement). Objects stored at a different
   * life_span are not modified. Clearing an absent key is a no-op and does not allocate parent
   * FilterState instances.
   * @param data_name the name of the data to clear.
   * @param life_span indicates the life span from which to clear the object.
   */
  virtual void clearData(absl::string_view data_name,
                         LifeSpan life_span = LifeSpan::FilterChain) PURE;

  /**
   * @param data_name the name of the data being looked up.
   * @return a typed pointer to the stored data or nullptr if the data does not exist or the data
   * type does not match the expected type.
   */
  template <typename T> const T* getDataReadOnly(absl::string_view data_name) const {
    return dynamic_cast<const T*>(getDataReadOnlyGeneric(data_name));
  }

  /**
   * @param data_name the name of the data being looked up.
   * @return a const pointer to the stored data or nullptr if the data does not exist.
   */
  virtual const Object* getDataReadOnlyGeneric(absl::string_view data_name) const PURE;

  /**
   * @param data_name the name of the data being looked up.
   * @return a typed pointer to the stored data or nullptr if the data does not exist or the data
   * type does not match the expected type.
   */
  template <typename T> T* getDataMutable(absl::string_view data_name) {
    return dynamic_cast<T*>(getDataMutableGeneric(data_name));
  }

  /**
   * @param data_name the name of the data being looked up.
   * @return a pointer to the stored data or nullptr if the data does not exist.
   */
  virtual Object* getDataMutableGeneric(absl::string_view data_name) PURE;

  /**
   * @param data_name the name of the data being looked up.
   * @return a shared pointer to the stored data or nullptr if the data does not exist.
   */
  virtual std::shared_ptr<Object> getDataSharedMutableGeneric(absl::string_view data_name) PURE;

  /**
   * @param data_name the name of the data being probed.
   * @return Whether data of the type and name specified exists in the
   * data store.
   */
  template <typename T> bool hasData(absl::string_view data_name) const {
    return getDataReadOnly<T>(data_name) != nullptr;
  }

  /**
   * @param data_name the name of the data being probed.
   * @return Whether data of any type and the name specified exists in the
   * data store.
   */
  virtual bool hasDataWithName(absl::string_view data_name) const PURE;

  /**
   * @param life_span the LifeSpan above which data existence is checked.
   * @return whether data of any type exist with LifeSpan greater than life_span.
   */
  virtual bool hasDataAtOrAboveLifeSpan(LifeSpan life_span) const PURE;

  /**
   * @return the LifeSpan of objects stored by this instance. Objects with
   * LifeSpan longer than this are handled recursively.
   */
  virtual LifeSpan lifeSpan() const PURE;

  /**
   * @return the pointer of the parent FilterState that has longer life span. nullptr means this is
   * either the top LifeSpan or the parent is not yet created.
   */
  virtual FilterStateSharedPtr parent() const PURE;

  /**
   * @return filter objects that are shared with the upstream connection.
   **/
  virtual ObjectsPtr objectsSharedWithUpstreamConnection() const PURE;

  static absl::string_view indexToName(FilterStateIndex index);
  static std::optional<FilterStateIndex> nameToIndex(absl::string_view name);

  /**
   * Stores a canonical IndexedFilterStateType<Index> object under Index, marking the slot
   * canonical so typed indexed getters can safely downcast via static_cast.
   * Passing nullptr stores a null entry, matching setData() behavior.
   *
   * Note that it is an error to call setIndexedData() twice on the same index with different
   * life_span.
   */
  template <FilterStateIndex Index>
  void setIndexedData(
      std::shared_ptr<IndexedFilterStateType<Index>> data,
      LifeSpan life_span = LifeSpan::FilterChain,
      StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) {
    setIndexedDataGeneric(Index, std::move(data), life_span, stream_sharing);
  }

  /**
   * @return a const pointer to the canonical IndexedFilterStateType<Index> object, or nullptr if
   * the key is unset, null, or holds an incompatible Object type. Casts via static_cast when
   * the slot was written through compile-time setIndexedData<Index>(), and falls back to
   * dynamic_cast for unmarked slots (e.g., objects written via setData() or legacy
   * setIndexedData()).
   */
  template <FilterStateIndex Index>
  const IndexedFilterStateType<Index>* getIndexedDataReadOnly() const {
    bool is_canonical = false;
    const Object* object = getIndexedDataReadOnlyCanonical(Index, is_canonical);
    if (object == nullptr) {
      return nullptr;
    }
    if (is_canonical) {
      SLOW_ASSERT(static_cast<const Object*>(
                      dynamic_cast<const IndexedFilterStateType<Index>*>(object)) == object);
      return static_cast<const IndexedFilterStateType<Index>*>(object);
    }
    return dynamic_cast<const IndexedFilterStateType<Index>*>(object);
  }

  /**
   * @return a const pointer to any Object stored under index (canonical or non-canonical), or
   * nullptr if unset or null.
   */
  virtual const Object* getIndexedDataReadOnlyGeneric(FilterStateIndex index) const PURE;

  /**
   * @return a mutable pointer to the canonical IndexedFilterStateType<Index> object, or nullptr if
   * the key is unset, null, or holds an incompatible Object type. Casts via static_cast when
   * the slot was written through compile-time setIndexedData<Index>(), and falls back to
   * dynamic_cast for unmarked slots.
   */
  template <FilterStateIndex Index> IndexedFilterStateType<Index>* getIndexedDataMutable() {
    bool is_canonical = false;
    Object* object = getIndexedDataMutableCanonical(Index, is_canonical);
    if (object == nullptr) {
      return nullptr;
    }
    if (is_canonical) {
      SLOW_ASSERT(static_cast<const Object*>(
                      dynamic_cast<IndexedFilterStateType<Index>*>(object)) == object);
      return static_cast<IndexedFilterStateType<Index>*>(object);
    }
    return dynamic_cast<IndexedFilterStateType<Index>*>(object);
  }

  // Legacy runtime-indexed overloads retained for downstream migration compatibility; prefer the
  // compile-time <FilterStateIndex> templates above.
  virtual void setIndexedData(
      FilterStateIndex index, std::shared_ptr<Object> data,
      LifeSpan life_span = LifeSpan::FilterChain,
      StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) PURE;

  /**
   * Removes any stored object for @p index at @p life_span (or at this instance if
   * @p life_span <= lifeSpan(), matching setIndexedData() placement). Objects stored at a
   * different life_span are not modified. Clearing an absent or out-of-range index is a no-op and
   * does not allocate parent FilterState instances.
   * @param index the indexed key to clear.
   * @param life_span indicates the life span from which to clear the object.
   */
  virtual void clearIndexedData(FilterStateIndex index,
                                LifeSpan life_span = LifeSpan::FilterChain) PURE;

  template <typename T> const T* getIndexedDataReadOnly(FilterStateIndex index) const {
    return dynamic_cast<const T*>(getIndexedDataReadOnlyGeneric(index));
  }

  template <typename T> T* getIndexedDataMutable(FilterStateIndex index) {
    return dynamic_cast<T*>(getIndexedDataMutableGeneric(index));
  }

  /**
   * @return a mutable pointer to any Object stored under index (canonical or non-canonical), or
   * nullptr if unset or null.
   */
  virtual Object* getIndexedDataMutableGeneric(FilterStateIndex index) PURE;

  /**
   * @return a shared pointer to any Object stored under index (canonical or non-canonical), or
   * nullptr if unset or null.
   */
  virtual std::shared_ptr<Object> getIndexedDataSharedMutableGeneric(FilterStateIndex index) PURE;

  /**
   * @return whether an entry of any Object type (including nullptr, matching setData()) exists
   * under index, matching hasDataWithName(indexToName(index)).
   */
  virtual bool hasIndexedData(FilterStateIndex index) const PURE;

  /**
   * Returns the stored Object* at index and sets is_canonical to true only if the slot was written
   * via compile-time setIndexedData<Index>(). Setting is_canonical = true promises that the
   * returned non-null Object* points directly to IndexedFilterStateType<index>'s own
   * FilterState::Object base subobject; getIndexedDataReadOnly<Index>() and
   * getIndexedDataMutable<Index>() rely on this promise to perform an unchecked static_cast in
   * release builds.
   *
   * Subclasses should override both getIndexedDataReadOnlyCanonical() and
   * getIndexedDataMutableCanonical(), or neither. Both default to setting is_canonical = false and
   * delegating to getIndexedData*Generic(index) so external subclasses and mocks safely fall back
   * to dynamic_cast without needing to override.
   */
  virtual const Object* getIndexedDataReadOnlyCanonical(FilterStateIndex index,
                                                        bool& is_canonical) const {
    is_canonical = false;
    return getIndexedDataReadOnlyGeneric(index);
  }
  virtual Object* getIndexedDataMutableCanonical(FilterStateIndex index, bool& is_canonical) {
    is_canonical = false;
    return getIndexedDataMutableGeneric(index);
  }

protected:
  friend class FilterStateImpl;

  /**
   * Forwards a canonical indexed write from a FilterState subclass (e.g. a wrapper or overlay)
   * to a wrapped target without exposing setIndexedDataGeneric() to external callers.
   */
  static void setIndexedDataGenericOn(
      FilterState& target, FilterStateIndex index, std::shared_ptr<Object> data,
      LifeSpan life_span = LifeSpan::FilterChain,
      StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) {
    target.setIndexedDataGeneric(index, std::move(data), life_span, stream_sharing);
  }

  /**
   * Stores an object already converted to the canonical IndexedFilterStateType<Index>'s own
   * FilterState::Object base subobject by compile-time setIndexedData<Index>().
   * Defaults to setIndexedData() so external subclasses and mocks do not need to override it.
   */
  virtual void setIndexedDataGeneric(
      FilterStateIndex index, std::shared_ptr<Object> data,
      LifeSpan life_span = LifeSpan::FilterChain,
      StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) {
    setIndexedData(index, std::move(data), life_span, stream_sharing);
  }
};

} // namespace StreamInfo
} // namespace Envoy
