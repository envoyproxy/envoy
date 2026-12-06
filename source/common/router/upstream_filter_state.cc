#include "source/common/router/upstream_filter_state.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "envoy/stream_info/filter_state.h"

#include "source/common/common/assert.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {

namespace {

struct StringKeyOps {
  using Key = absl::string_view;

  static bool has(const StreamInfo::FilterState& fs, Key key) { return fs.hasDataWithName(key); }
  static const StreamInfo::FilterState::Object* getReadOnly(const StreamInfo::FilterState& fs,
                                                            Key key) {
    return fs.getDataReadOnlyGeneric(key);
  }
  static std::shared_ptr<StreamInfo::FilterState::Object>
  getSharedMutable(StreamInfo::FilterState& fs, Key key) {
    return fs.getDataSharedMutableGeneric(key);
  }
  static void set(StreamInfo::FilterState& fs, Key key,
                  std::shared_ptr<StreamInfo::FilterState::Object> data,
                  StreamInfo::FilterState::LifeSpan life_span) {
    fs.setData(key, std::move(data), life_span, StreamInfo::StreamSharingMayImpactPooling::None);
  }
  static std::string violationMessage(Key key) {
    return absl::StrCat("FilterStateAccessViolation: FilterState::setData<T> "
                        "called twice with conflicting life_span on the same "
                        "data_name: ",
                        key, ".");
  }
};

struct IndexedKeyOps {
  using Key = StreamInfo::FilterStateIndex;

  static bool has(const StreamInfo::FilterState& fs, Key key) { return fs.hasIndexedData(key); }
  static const StreamInfo::FilterState::Object* getReadOnly(const StreamInfo::FilterState& fs,
                                                            Key key) {
    return fs.getIndexedDataReadOnlyGeneric(key);
  }
  static std::shared_ptr<StreamInfo::FilterState::Object>
  getSharedMutable(StreamInfo::FilterState& fs, Key key) {
    return fs.getIndexedDataSharedMutableGeneric(key);
  }
  static void set(StreamInfo::FilterState& fs, Key key,
                  std::shared_ptr<StreamInfo::FilterState::Object> data,
                  StreamInfo::FilterState::LifeSpan life_span) {
    fs.setIndexedData(key, std::move(data), life_span,
                      StreamInfo::StreamSharingMayImpactPooling::None);
  }
  static std::string violationMessage(Key key) {
    return absl::StrCat("FilterStateAccessViolation: FilterState::setIndexedData<T> "
                        "called twice with conflicting life_span on index: ",
                        static_cast<size_t>(key), ".");
  }
};

} // namespace

// FilterState view backing UpstreamInfo::upstreamFilterState() (%UPSTREAM_FILTER_STATE%).
// Serves both the FilterChain tier (checking local_filter_chain_state_,
// shared_request_filter_state_, and upstream_conn_filter_state_) and its Request-tier parent()
// view (skipping local_filter_chain_state_ and chaining to upstream_conn_filter_state_) without
// falling back to downstream-only keys. Writes at >= LifeSpan::Connection target
// upstream_conn_filter_state_, while shorter lifespans delegate to parent_.
class UpstreamFilterState::UpstreamOnlyFilterStateView : public StreamInfo::FilterState {
public:
  UpstreamOnlyFilterStateView(std::shared_ptr<UpstreamFilterState> parent,
                              StreamInfo::FilterState::LifeSpan life_span)
      : parent_(std::move(parent)), life_span_(life_span) {
    ASSERT(life_span_ == StreamInfo::FilterState::LifeSpan::FilterChain ||
           life_span_ == StreamInfo::FilterState::LifeSpan::Request);
  }

  void setData(absl::string_view data_name, std::shared_ptr<Object> data,
               StreamInfo::FilterState::LifeSpan life_span,
               StreamInfo::StreamSharingMayImpactPooling /*stream_sharing*/) override {
    setDataImpl<StringKeyOps>(data_name, std::move(data), life_span);
  }

  bool hasDataWithName(absl::string_view data_name) const override {
    return hasImpl<StringKeyOps>(data_name);
  }

  const Object* getDataReadOnlyGeneric(absl::string_view data_name) const override {
    return getReadOnlyImpl<StringKeyOps>(data_name);
  }

  Object* getDataMutableGeneric(absl::string_view data_name) override {
    return getDataSharedMutableGeneric(data_name).get();
  }

  std::shared_ptr<Object> getDataSharedMutableGeneric(absl::string_view data_name) override {
    return getSharedMutableImpl<StringKeyOps>(data_name);
  }

  bool hasDataAtOrAboveLifeSpan(StreamInfo::FilterState::LifeSpan life_span) const override {
    const auto* conn = parent_->upstream_conn_filter_state_.get();
    return (includeFilterChain() &&
            parent_->local_filter_chain_state_.hasDataAtOrAboveLifeSpan(life_span)) ||
           parent_->shared_request_filter_state_->hasDataAtOrAboveLifeSpan(life_span) ||
           (conn != nullptr && conn->hasDataAtOrAboveLifeSpan(life_span));
  }

  StreamInfo::FilterState::ObjectsPtr objectsSharedWithUpstreamConnection() const override {
    const auto* conn = parent_->upstream_conn_filter_state_.get();
    return conn != nullptr ? conn->objectsSharedWithUpstreamConnection()
                           : std::make_unique<StreamInfo::FilterState::Objects>();
  }

  using StreamInfo::FilterState::setIndexedData;
  void setIndexedData(StreamInfo::FilterStateIndex index, std::shared_ptr<Object> data,
                      StreamInfo::FilterState::LifeSpan life_span,
                      StreamInfo::StreamSharingMayImpactPooling /*stream_sharing*/) override {
    if (static_cast<size_t>(index) < StreamInfo::FilterStateIndexCount) {
      setDataImpl<IndexedKeyOps>(index, std::move(data), life_span);
    }
  }

  const Object* getIndexedDataReadOnlyGeneric(StreamInfo::FilterStateIndex index) const override {
    return getReadOnlyImpl<IndexedKeyOps>(index);
  }

  Object* getIndexedDataMutableGeneric(StreamInfo::FilterStateIndex index) override {
    return getIndexedDataSharedMutableGeneric(index).get();
  }

  std::shared_ptr<Object>
  getIndexedDataSharedMutableGeneric(StreamInfo::FilterStateIndex index) override {
    return getSharedMutableImpl<IndexedKeyOps>(index);
  }

  bool hasIndexedData(StreamInfo::FilterStateIndex index) const override {
    return hasImpl<IndexedKeyOps>(index);
  }

  StreamInfo::FilterState::LifeSpan lifeSpan() const override { return life_span_; }

  StreamInfo::FilterStateSharedPtr parent() const override {
    if (includeFilterChain()) {
      return std::make_shared<UpstreamOnlyFilterStateView>(
          parent_, StreamInfo::FilterState::LifeSpan::Request);
    }
    return parent_->upstream_conn_filter_state_;
  }

private:
  bool includeFilterChain() const {
    return life_span_ == StreamInfo::FilterState::LifeSpan::FilterChain;
  }

  template <typename KeyOps> bool hasImpl(typename KeyOps::Key key) const {
    const auto* conn = parent_->upstream_conn_filter_state_.get();
    return (includeFilterChain() && KeyOps::has(parent_->local_filter_chain_state_, key)) ||
           KeyOps::has(*parent_->shared_request_filter_state_, key) ||
           (conn != nullptr && KeyOps::has(*conn, key));
  }

  template <typename KeyOps>
  const StreamInfo::FilterState* resolveSource(typename KeyOps::Key key) const {
    if (includeFilterChain() && KeyOps::has(parent_->local_filter_chain_state_, key)) {
      if (parent_->committed_ && KeyOps::has(*parent_->downstream_filter_state_, key)) {
        return parent_->downstream_filter_state_.get();
      }
      return &parent_->local_filter_chain_state_;
    }
    if (KeyOps::has(*parent_->shared_request_filter_state_, key)) {
      return KeyOps::has(*parent_->downstream_filter_state_, key)
                 ? parent_->downstream_filter_state_.get()
                 : parent_->shared_request_filter_state_.get();
    }
    return parent_->upstream_conn_filter_state_.get();
  }

  template <typename KeyOps> const Object* getReadOnlyImpl(typename KeyOps::Key key) const {
    const auto* src = resolveSource<KeyOps>(key);
    return src != nullptr ? KeyOps::getReadOnly(*src, key) : nullptr;
  }

  template <typename KeyOps>
  std::shared_ptr<Object> getSharedMutableImpl(typename KeyOps::Key key) {
    auto* src = const_cast<StreamInfo::FilterState*>(resolveSource<KeyOps>(key));
    return src != nullptr ? KeyOps::getSharedMutable(*src, key) : nullptr;
  }

  template <typename KeyOps>
  void setDataImpl(typename KeyOps::Key key, std::shared_ptr<Object> data,
                   StreamInfo::FilterState::LifeSpan life_span) {
    const auto effective_life_span = std::max(life_span, life_span_);
    if (effective_life_span >= StreamInfo::FilterState::LifeSpan::Connection) {
      if (KeyOps::has(parent_->local_filter_chain_state_, key) ||
          KeyOps::has(*parent_->shared_request_filter_state_, key)) {
        IS_ENVOY_BUG(KeyOps::violationMessage(key));
        return;
      }
      KeyOps::set(parent_->ensureUpstreamConnFilterState(), key, std::move(data),
                  StreamInfo::FilterState::LifeSpan::Connection);
      return;
    }
    if (parent_->upstream_conn_filter_state_ != nullptr &&
        KeyOps::has(*parent_->upstream_conn_filter_state_, key)) {
      IS_ENVOY_BUG(KeyOps::violationMessage(key));
      return;
    }
    parent_->setDataImpl<KeyOps>(key, std::move(data), effective_life_span);
  }

  std::shared_ptr<UpstreamFilterState> parent_;
  const StreamInfo::FilterState::LifeSpan life_span_;
};

UpstreamFilterState::UpstreamFilterState(
    StreamInfo::FilterStateSharedPtr downstream_filter_state,
    StreamInfo::FilterStateSharedPtr shared_request_lifespan_filter_state)
    : downstream_filter_state_(std::move(downstream_filter_state)),
      local_filter_chain_state_(StreamInfo::FilterState::LifeSpan::FilterChain),
      shared_request_filter_state_(shared_request_lifespan_filter_state != nullptr
                                       ? std::move(shared_request_lifespan_filter_state)
                                       : std::make_shared<StreamInfo::FilterStateImpl>(
                                             StreamInfo::FilterState::LifeSpan::Request)) {
  ASSERT(downstream_filter_state_ != nullptr);
  ASSERT(shared_request_filter_state_->lifeSpan() == StreamInfo::FilterState::LifeSpan::Request);
}

StreamInfo::FilterStateSharedPtr UpstreamFilterState::upstreamOnlyFilterState() {
  ASSERT(!weak_from_this().expired());
  return std::make_shared<UpstreamOnlyFilterStateView>(
      shared_from_this(), StreamInfo::FilterState::LifeSpan::FilterChain);
}

StreamInfo::FilterState& UpstreamFilterState::ensureUpstreamConnFilterState() {
  if (upstream_conn_filter_state_ == nullptr) {
    pre_pool_conn_filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
        StreamInfo::FilterState::LifeSpan::Connection);
    upstream_conn_filter_state_ = pre_pool_conn_filter_state_;
  }
  return *upstream_conn_filter_state_;
}

void UpstreamFilterState::bindUpstreamConnectionFilterState(
    StreamInfo::FilterStateSharedPtr conn_filter_state) {
  if (conn_filter_state == nullptr || conn_filter_state == upstream_conn_filter_state_) {
    return;
  }
  if (pre_pool_conn_filter_state_ != nullptr) {
    pre_pool_conn_filter_state_->mergeInto(*conn_filter_state,
                                           StreamInfo::FilterState::LifeSpan::Connection);
    pre_pool_conn_filter_state_.reset();
  }
  upstream_conn_filter_state_ = std::move(conn_filter_state);
}

void UpstreamFilterState::commitToDownstream() {
  if (committed_) {
    return;
  }
  committed_ = true;
  local_filter_chain_state_.mergeInto(*downstream_filter_state_,
                                      StreamInfo::FilterState::LifeSpan::FilterChain);
  if (const StreamInfo::FilterStateSharedPtr ds_parent = downstream_filter_state_->parent();
      ds_parent != nullptr) {
    local_filter_chain_state_.eraseKeysPresentIn(*ds_parent);
  }
}

template <typename KeyOps>
void UpstreamFilterState::setDataImpl(typename KeyOps::Key key, std::shared_ptr<Object> data,
                                      StreamInfo::FilterState::LifeSpan life_span) {
  if (life_span >= StreamInfo::FilterState::LifeSpan::Connection) {
    if (KeyOps::has(local_filter_chain_state_, key) ||
        KeyOps::has(*shared_request_filter_state_, key)) {
      IS_ENVOY_BUG(KeyOps::violationMessage(key));
      return;
    }
    KeyOps::set(*downstream_filter_state_, key, std::move(data),
                StreamInfo::FilterState::LifeSpan::Connection);
    return;
  }

  if (life_span == StreamInfo::FilterState::LifeSpan::Request) {
    if (KeyOps::has(local_filter_chain_state_, key)) {
      IS_ENVOY_BUG(KeyOps::violationMessage(key));
      return;
    }
    KeyOps::set(*downstream_filter_state_, key, data, StreamInfo::FilterState::LifeSpan::Request);
    // Only mirror into shared upstream Request storage if downstream actually stored the write at
    // its target tier (the first tier with lifeSpan() >= Request, collapsing into Connection when
    // downstream_filter_state_ has LifeSpan::Connection) rather than rejecting a lifespan
    // collision, including when the caller re-passed the same Object pointer.
    StreamInfo::FilterStateSharedPtr ds_target = downstream_filter_state_;
    while (ds_target != nullptr &&
           ds_target->lifeSpan() < StreamInfo::FilterState::LifeSpan::Request) {
      ds_target = ds_target->parent();
    }
    const StreamInfo::FilterStateSharedPtr ds_above =
        ds_target != nullptr ? ds_target->parent() : nullptr;
    if (ds_target != nullptr && KeyOps::has(*ds_target, key) &&
        (ds_above == nullptr || !KeyOps::has(*ds_above, key)) &&
        KeyOps::getReadOnly(*ds_target, key) == data.get()) {
      KeyOps::set(*shared_request_filter_state_, key, std::move(data),
                  StreamInfo::FilterState::LifeSpan::Request);
    }
    return;
  }

  if (KeyOps::has(*shared_request_filter_state_, key)) {
    IS_ENVOY_BUG(KeyOps::violationMessage(key));
    return;
  }
  if (committed_) {
    if (const StreamInfo::FilterStateSharedPtr ds_parent = downstream_filter_state_->parent();
        ds_parent != nullptr && KeyOps::has(*ds_parent, key)) {
      // Let downstream_filter_state_ emit the standard FilterStateAccessViolation without
      // mutating local_filter_chain_state_.
      KeyOps::set(*downstream_filter_state_, key, std::move(data), life_span);
      return;
    }
    KeyOps::set(*downstream_filter_state_, key, data, life_span);
  }
  KeyOps::set(local_filter_chain_state_, key, std::move(data), life_span);
}

void UpstreamFilterState::setData(absl::string_view data_name, std::shared_ptr<Object> data,
                                  StreamInfo::FilterState::LifeSpan life_span,
                                  StreamInfo::StreamSharingMayImpactPooling /*stream_sharing*/) {
  setDataImpl<StringKeyOps>(data_name, std::move(data), life_span);
}

bool UpstreamFilterState::hasDataWithName(absl::string_view data_name) const {
  return (!committed_ && local_filter_chain_state_.hasDataWithName(data_name)) ||
         downstream_filter_state_->hasDataWithName(data_name);
}

const StreamInfo::FilterState::Object*
UpstreamFilterState::getDataReadOnlyGeneric(absl::string_view data_name) const {
  if (!committed_ && local_filter_chain_state_.hasDataWithName(data_name)) {
    return local_filter_chain_state_.getDataReadOnlyGeneric(data_name);
  }
  return downstream_filter_state_->getDataReadOnlyGeneric(data_name);
}

StreamInfo::FilterState::Object*
UpstreamFilterState::getDataMutableGeneric(absl::string_view data_name) {
  return getDataSharedMutableGeneric(data_name).get();
}

std::shared_ptr<StreamInfo::FilterState::Object>
UpstreamFilterState::getDataSharedMutableGeneric(absl::string_view data_name) {
  if (!committed_ && local_filter_chain_state_.hasDataWithName(data_name)) {
    return local_filter_chain_state_.getDataSharedMutableGeneric(data_name);
  }
  return downstream_filter_state_->getDataSharedMutableGeneric(data_name);
}

bool UpstreamFilterState::hasDataAtOrAboveLifeSpan(
    StreamInfo::FilterState::LifeSpan life_span) const {
  return (!committed_ && local_filter_chain_state_.hasDataAtOrAboveLifeSpan(life_span)) ||
         downstream_filter_state_->hasDataAtOrAboveLifeSpan(life_span);
}

StreamInfo::FilterState::ObjectsPtr
UpstreamFilterState::objectsSharedWithUpstreamConnection() const {
  return downstream_filter_state_->objectsSharedWithUpstreamConnection();
}

void UpstreamFilterState::setIndexedData(
    StreamInfo::FilterStateIndex index, std::shared_ptr<Object> data,
    StreamInfo::FilterState::LifeSpan life_span,
    StreamInfo::StreamSharingMayImpactPooling /*stream_sharing*/) {
  if (static_cast<size_t>(index) < StreamInfo::FilterStateIndexCount) {
    setDataImpl<IndexedKeyOps>(index, std::move(data), life_span);
  }
}

const StreamInfo::FilterState::Object*
UpstreamFilterState::getIndexedDataReadOnlyGeneric(StreamInfo::FilterStateIndex index) const {
  if (!committed_ && local_filter_chain_state_.hasIndexedData(index)) {
    return local_filter_chain_state_.getIndexedDataReadOnlyGeneric(index);
  }
  return downstream_filter_state_->getIndexedDataReadOnlyGeneric(index);
}

StreamInfo::FilterState::Object*
UpstreamFilterState::getIndexedDataMutableGeneric(StreamInfo::FilterStateIndex index) {
  return getIndexedDataSharedMutableGeneric(index).get();
}

std::shared_ptr<StreamInfo::FilterState::Object>
UpstreamFilterState::getIndexedDataSharedMutableGeneric(StreamInfo::FilterStateIndex index) {
  if (!committed_ && local_filter_chain_state_.hasIndexedData(index)) {
    return local_filter_chain_state_.getIndexedDataSharedMutableGeneric(index);
  }
  return downstream_filter_state_->getIndexedDataSharedMutableGeneric(index);
}

bool UpstreamFilterState::hasIndexedData(StreamInfo::FilterStateIndex index) const {
  return (!committed_ && local_filter_chain_state_.hasIndexedData(index)) ||
         downstream_filter_state_->hasIndexedData(index);
}

} // namespace Router
} // namespace Envoy
