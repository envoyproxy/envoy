#include "source/common/router/upstream_filter_state.h"

#include <cstddef>
#include <memory>
#include <utility>

#include "envoy/stream_info/filter_state.h"

#include "source/common/common/assert.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {
namespace {

StreamInfo::FilterStateSharedPtr
resolveSharedParent(const StreamInfo::FilterStateSharedPtr& downstream_fs) {
  if (downstream_fs->lifeSpan() < StreamInfo::FilterState::LifeSpan::Request) {
    if (auto parent = downstream_fs->parent(); parent != nullptr) {
      return parent;
    }
    if (auto* impl = dynamic_cast<StreamInfo::FilterStateImpl*>(downstream_fs.get())) {
      return impl->ensureParent();
    }
    return nullptr;
  }
  // When downstream_fs is already at Request or Connection lifespan (e.g. TcpProxy uses the
  // downstream connection's FilterState at LifeSpan::Connection), keep downstream_fs->parent() so
  // pre-commit FilterChain writes stage cleanly and collapse onto downstream_fs on commit without
  // false parent collisions.
  return downstream_fs->parent();
}

} // namespace

UpstreamFilterState::UpstreamFilterState(StreamInfo::FilterStateSharedPtr downstream_filter_state)
    : downstream_filter_state_(std::move(downstream_filter_state)),
      local_filter_chain_state_(resolveSharedParent(downstream_filter_state_),
                                StreamInfo::FilterState::LifeSpan::FilterChain) {
  ASSERT(downstream_filter_state_ != nullptr);
}

void UpstreamFilterState::commitToDownstream() {
  if (committed_) {
    return;
  }
  committed_ = true;
  local_filter_chain_state_.moveLocalInto(*downstream_filter_state_);
}

void UpstreamFilterState::setData(absl::string_view data_name, std::shared_ptr<Object> data,
                                  StreamInfo::FilterState::LifeSpan life_span,
                                  StreamInfo::StreamSharingMayImpactPooling /*stream_sharing*/) {
  if (committed_) {
    downstream_filter_state_->setData(data_name, std::move(data), life_span,
                                      StreamInfo::StreamSharingMayImpactPooling::None);
    return;
  }
  if (life_span > StreamInfo::FilterState::LifeSpan::FilterChain) {
    if (local_filter_chain_state_.hasLocalDataWithName(data_name)) {
      IS_ENVOY_BUG(absl::StrCat("FilterStateAccessViolation: FilterState::setData<T> "
                                "called twice with conflicting life_span on the same "
                                "data_name: ",
                                data_name, "."));
      return;
    }
    downstream_filter_state_->setData(data_name, std::move(data), life_span,
                                      StreamInfo::StreamSharingMayImpactPooling::None);
    return;
  }
  local_filter_chain_state_.setData(data_name, std::move(data), life_span,
                                    StreamInfo::StreamSharingMayImpactPooling::None);
}

void UpstreamFilterState::clearData(absl::string_view data_name,
                                    StreamInfo::FilterState::LifeSpan life_span) {
  if (committed_ || life_span > StreamInfo::FilterState::LifeSpan::FilterChain) {
    downstream_filter_state_->clearData(data_name, life_span);
    return;
  }
  local_filter_chain_state_.clearData(data_name, life_span);
}

bool UpstreamFilterState::hasDataWithName(absl::string_view data_name) const {
  if (!committed_ && local_filter_chain_state_.hasLocalDataWithName(data_name)) {
    return true;
  }
  return downstream_filter_state_->hasDataWithName(data_name);
}

const StreamInfo::FilterState::Object*
UpstreamFilterState::getDataReadOnlyGeneric(absl::string_view data_name) const {
  if (!committed_) {
    if (auto obj = local_filter_chain_state_.getLocalDataReadOnlyGeneric(data_name);
        obj.has_value()) {
      return *obj;
    }
  }
  return downstream_filter_state_->getDataReadOnlyGeneric(data_name);
}

StreamInfo::FilterState::Object*
UpstreamFilterState::getDataMutableGeneric(absl::string_view data_name) {
  return getDataSharedMutableGeneric(data_name).get();
}

std::shared_ptr<StreamInfo::FilterState::Object>
UpstreamFilterState::getDataSharedMutableGeneric(absl::string_view data_name) {
  if (!committed_) {
    if (auto obj = local_filter_chain_state_.getLocalDataSharedMutableGeneric(data_name);
        obj.has_value()) {
      return *obj;
    }
  }
  return downstream_filter_state_->getDataSharedMutableGeneric(data_name);
}

bool UpstreamFilterState::hasDataAtOrAboveLifeSpan(
    StreamInfo::FilterState::LifeSpan life_span) const {
  if (!committed_ && life_span <= StreamInfo::FilterState::LifeSpan::FilterChain &&
      local_filter_chain_state_.hasLocalData()) {
    return true;
  }
  return downstream_filter_state_->hasDataAtOrAboveLifeSpan(life_span);
}

StreamInfo::FilterState::ObjectsPtr
UpstreamFilterState::objectsSharedWithUpstreamConnection() const {
  return downstream_filter_state_->objectsSharedWithUpstreamConnection();
}

void UpstreamFilterState::setIndexedData(
    StreamInfo::FilterStateIndex index, std::shared_ptr<Object> data,
    StreamInfo::FilterState::LifeSpan life_span,
    StreamInfo::StreamSharingMayImpactPooling /*stream_sharing*/) {
  setIndexedDataImpl(index, std::move(data), /*is_canonical=*/false, life_span);
}

void UpstreamFilterState::clearIndexedData(StreamInfo::FilterStateIndex index,
                                           StreamInfo::FilterState::LifeSpan life_span) {
  if (committed_ || life_span > StreamInfo::FilterState::LifeSpan::FilterChain) {
    downstream_filter_state_->clearIndexedData(index, life_span);
    return;
  }
  local_filter_chain_state_.clearIndexedData(index, life_span);
}

void UpstreamFilterState::setIndexedDataGeneric(
    StreamInfo::FilterStateIndex index, std::shared_ptr<Object> data,
    StreamInfo::FilterState::LifeSpan life_span,
    StreamInfo::StreamSharingMayImpactPooling /*stream_sharing*/) {
  setIndexedDataImpl(index, std::move(data), /*is_canonical=*/true, life_span);
}

void UpstreamFilterState::setIndexedDataImpl(StreamInfo::FilterStateIndex index,
                                             std::shared_ptr<Object> data, bool is_canonical,
                                             StreamInfo::FilterState::LifeSpan life_span) {
  if (static_cast<size_t>(index) >= StreamInfo::FilterStateIndexCount) {
    return;
  }
  auto dispatch = [&](StreamInfo::FilterState& target) {
    if (is_canonical) {
      setIndexedDataGenericOn(target, index, std::move(data), life_span,
                              StreamInfo::StreamSharingMayImpactPooling::None);
    } else {
      target.setIndexedData(index, std::move(data), life_span,
                            StreamInfo::StreamSharingMayImpactPooling::None);
    }
  };
  if (committed_) {
    dispatch(*downstream_filter_state_);
    return;
  }
  if (life_span > StreamInfo::FilterState::LifeSpan::FilterChain) {
    if (local_filter_chain_state_.hasLocalIndexedData(index)) {
      IS_ENVOY_BUG(absl::StrCat("FilterStateAccessViolation: FilterState::setIndexedData<T> "
                                "called twice with conflicting life_span on index: ",
                                static_cast<size_t>(index), "."));
      return;
    }
    dispatch(*downstream_filter_state_);
    return;
  }
  dispatch(local_filter_chain_state_);
}

const StreamInfo::FilterState::Object*
UpstreamFilterState::getIndexedDataReadOnlyGeneric(StreamInfo::FilterStateIndex index) const {
  if (!committed_) {
    if (auto obj = local_filter_chain_state_.getLocalIndexedDataReadOnlyGeneric(index);
        obj.has_value()) {
      return *obj;
    }
  }
  return downstream_filter_state_->getIndexedDataReadOnlyGeneric(index);
}

StreamInfo::FilterState::Object*
UpstreamFilterState::getIndexedDataMutableGeneric(StreamInfo::FilterStateIndex index) {
  return getIndexedDataSharedMutableGeneric(index).get();
}

std::shared_ptr<StreamInfo::FilterState::Object>
UpstreamFilterState::getIndexedDataSharedMutableGeneric(StreamInfo::FilterStateIndex index) {
  if (!committed_) {
    if (auto obj = local_filter_chain_state_.getLocalIndexedDataSharedMutableGeneric(index);
        obj.has_value()) {
      return *obj;
    }
  }
  return downstream_filter_state_->getIndexedDataSharedMutableGeneric(index);
}

bool UpstreamFilterState::hasIndexedData(StreamInfo::FilterStateIndex index) const {
  if (!committed_ && local_filter_chain_state_.hasLocalIndexedData(index)) {
    return true;
  }
  return downstream_filter_state_->hasIndexedData(index);
}

const StreamInfo::FilterState::Object*
UpstreamFilterState::getIndexedDataReadOnlyCanonical(StreamInfo::FilterStateIndex index,
                                                     bool& is_canonical) const {
  if (!committed_) {
    if (auto obj =
            local_filter_chain_state_.getLocalIndexedDataReadOnlyCanonical(index, is_canonical);
        obj.has_value()) {
      return *obj;
    }
  }
  return downstream_filter_state_->getIndexedDataReadOnlyCanonical(index, is_canonical);
}

StreamInfo::FilterState::Object*
UpstreamFilterState::getIndexedDataMutableCanonical(StreamInfo::FilterStateIndex index,
                                                    bool& is_canonical) {
  if (!committed_) {
    if (auto obj =
            local_filter_chain_state_.getLocalIndexedDataMutableCanonical(index, is_canonical);
        obj.has_value()) {
      return *obj;
    }
  }
  return downstream_filter_state_->getIndexedDataMutableCanonical(index, is_canonical);
}

} // namespace Router
} // namespace Envoy
