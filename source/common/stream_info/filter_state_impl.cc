#include "source/common/stream_info/filter_state_impl.h"

#include <cstddef>

#include "envoy/common/exception.h"

#include "source/common/common/compiled_string_map.h"
#include "source/common/common/macros.h"

namespace Envoy {
namespace StreamInfo {

absl::string_view FilterState::indexToName(FilterStateIndex index) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return "";
  }
  static constexpr std::array<absl::string_view, FilterStateIndexCount> names = {
#define GENERATE_NAMES(enum_val, string_val) string_val,
      FOR_EACH_FILTER_STATE_INDEX(GENERATE_NAMES)
#undef GENERATE_NAMES
  };
  return names[idx];
}

std::optional<FilterStateIndex> FilterState::nameToIndex(absl::string_view name) {
  static const auto map = []() {
    CompiledStringMap<uint32_t> m;
    std::vector<CompiledStringMap<uint32_t>::KV> contents;
    for (uint32_t i = 0; i < FilterStateIndexCount; ++i) {
      const FilterStateIndex idx = static_cast<FilterStateIndex>(i);
      contents.push_back({indexToName(idx), i + 1});
    }
    m.compile(std::move(contents));
    return m;
  }();
  const uint32_t val = map.find(name);
  if (val == 0) {
    return std::nullopt;
  }
  return static_cast<FilterStateIndex>(val - 1);
}

void FilterStateImpl::maybeCreateParent(FilterStateSharedPtr ancestor) {
  // If we already have a parent, or we're at the top span, we don't need to create
  // a parent.
  if (parent_ != nullptr || life_span_ >= FilterState::LifeSpan::TopSpan) {
    return;
  }

  const auto parent_life_span = FilterState::LifeSpan(life_span_ + 1);

  // No ancestor, or the provided ancestor has a shorter life span than the parent
  // we need to create, so we create a new parent.
  if (ancestor == nullptr || ancestor->lifeSpan() < parent_life_span) {
    parent_ = std::make_shared<FilterStateImpl>(parent_life_span);
    return;
  }

  // The ancestor is our immediate parent, use it.
  if (ancestor->lifeSpan() == parent_life_span) {
    parent_ = std::move(ancestor);
    return;
  }

  // The ancestor is not our immediate parent, so we need to create a chain of parents.
  parent_ = std::make_shared<FilterStateImpl>(std::move(ancestor), parent_life_span);
}

void FilterStateImpl::setData(absl::string_view data_name, std::shared_ptr<Object> data,
                              FilterState::LifeSpan life_span,
                              StreamSharingMayImpactPooling stream_sharing) {
  auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    setIndexedData(index.value(), std::move(data), life_span, stream_sharing);
    return;
  }
  if (life_span > life_span_) {
    if (hasDataWithNameInternally(data_name)) {
      IS_ENVOY_BUG(fmt::format("FilterStateAccessViolation: FilterState::setData<T> "
                               "called twice with "
                               "conflicting life_span on the same data_name: {}.",
                               data_name));
      return;
    }
    // Note if ancestor argument of ctor is not nullptr, parent will be created at the time of
    // construction directly and this call will be a no-op.
    // So we only need to consider the case where ancestor is nullptr.
    maybeCreateParent(nullptr);
    parent_->setData(data_name, std::move(data), life_span, stream_sharing);
    return;
  }
  if (parent_ && parent_->hasDataWithName(data_name)) {
    IS_ENVOY_BUG(
        fmt::format("FilterStateAccessViolation: FilterState::setData<T> called twice with "
                    "conflicting life_span on the same data_name: {}.",
                    data_name));
    return;
  }

  StoredObject& stored = data_storage_[data_name];
  stored.data_ = std::move(data);
  stored.stream_sharing_ = stream_sharing;
}

bool FilterStateImpl::hasDataWithName(absl::string_view data_name) const {
  auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    return hasIndexedData(index.value());
  }
  return hasDataWithNameInternally(data_name) || (parent_ && parent_->hasDataWithName(data_name));
}

const FilterState::Object*
FilterStateImpl::getDataReadOnlyGeneric(absl::string_view data_name) const {
  auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    return getIndexedDataReadOnlyGeneric(index.value());
  }
  const auto it = data_storage_.find(data_name);

  if (it == data_storage_.end()) {
    if (parent_) {
      return parent_->getDataReadOnlyGeneric(data_name);
    }
    return nullptr;
  }

  return it->second.data_.get();
}

FilterState::Object* FilterStateImpl::getDataMutableGeneric(absl::string_view data_name) {
  return getDataSharedMutableGeneric(data_name).get();
}

std::shared_ptr<FilterState::Object>
FilterStateImpl::getDataSharedMutableGeneric(absl::string_view data_name) {
  auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    return getIndexedDataSharedMutableGeneric(index.value());
  }
  const auto it = data_storage_.find(data_name);

  if (it == data_storage_.end()) {
    if (parent_) {
      return parent_->getDataSharedMutableGeneric(data_name);
    }
    return nullptr;
  }

  return it->second.data_;
}

bool FilterStateImpl::hasDataAtOrAboveLifeSpan(FilterState::LifeSpan life_span) const {
  if (life_span > life_span_) {
    return parent_ && parent_->hasDataAtOrAboveLifeSpan(life_span);
  }
  const bool has_indexed_data = indexed_count_ > 0;
  const bool has_string_data = !data_storage_.empty();
  return has_string_data || has_indexed_data ||
         (parent_ && parent_->hasDataAtOrAboveLifeSpan(life_span));
}

FilterState::ObjectsPtr FilterStateImpl::objectsSharedWithUpstreamConnection() const {
  auto objects = parent_ ? parent_->objectsSharedWithUpstreamConnection()
                         : std::make_unique<FilterState::Objects>();
  for (const auto& [name, object] : data_storage_) {
    switch (object.stream_sharing_) {
    case StreamSharingMayImpactPooling::SharedWithUpstreamConnection:
      objects->push_back({object.data_, object.stream_sharing_, name});
      break;
    case StreamSharingMayImpactPooling::SharedWithUpstreamConnectionOnce:
      objects->push_back({object.data_, StreamSharingMayImpactPooling::None, name});
      break;
    default:
      break;
    }
  }
  for (size_t i = 0; i < FilterStateIndexCount; ++i) {
    const auto& object = indexed_data_storage_[i];
    if (object != nullptr) {
      const FilterStateIndex index = static_cast<FilterStateIndex>(i);
      switch (object->stream_sharing_) {
      case StreamSharingMayImpactPooling::SharedWithUpstreamConnection:
        objects->push_back(
            {object->data_, object->stream_sharing_, std::string(FilterState::indexToName(index))});
        break;
      case StreamSharingMayImpactPooling::SharedWithUpstreamConnectionOnce:
        objects->push_back({object->data_, StreamSharingMayImpactPooling::None,
                            std::string(FilterState::indexToName(index))});
        break;
      default:
        break;
      }
    }
  }
  return objects;
}

void FilterStateImpl::mergeInto(FilterState& target, FilterState::LifeSpan max_life_span) const {
  if (&target == this || life_span_ > max_life_span) {
    return;
  }
  if (const auto* parent_impl = dynamic_cast<const FilterStateImpl*>(parent_.get());
      parent_impl != nullptr) {
    parent_impl->mergeInto(target, max_life_span);
  }
  for (const auto& [name, obj] : data_storage_) {
    target.setData(name, obj.data_, life_span_, obj.stream_sharing_);
  }
  if (indexed_count_ > 0) {
    for (size_t i = 0; i < FilterStateIndexCount; ++i) {
      if (const auto& obj = indexed_data_storage_[i]; obj != nullptr) {
        target.setIndexedData(static_cast<FilterStateIndex>(i), obj->data_, life_span_,
                              obj->stream_sharing_);
      }
    }
  }
}

void FilterStateImpl::eraseKeysPresentIn(const FilterState& other) {
  if (&other == this) {
    data_storage_.clear();
    if (indexed_count_ > 0) {
      for (auto& obj : indexed_data_storage_) {
        obj.reset();
      }
      indexed_count_ = 0;
    }
    return;
  }
  absl::erase_if(data_storage_,
                 [&other](const auto& entry) { return other.hasDataWithName(entry.first); });
  if (indexed_count_ > 0) {
    for (size_t i = 0; i < FilterStateIndexCount; ++i) {
      if (indexed_data_storage_[i] != nullptr &&
          other.hasIndexedData(static_cast<FilterStateIndex>(i))) {
        indexed_data_storage_[i].reset();
        --indexed_count_;
      }
    }
  }
}

bool FilterStateImpl::hasDataWithNameInternally(absl::string_view data_name) const {
  return data_storage_.contains(data_name);
}

void FilterStateImpl::setIndexedData(FilterStateIndex index, std::shared_ptr<Object> data,
                                     FilterState::LifeSpan life_span,
                                     StreamSharingMayImpactPooling stream_sharing) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return;
  }
  if (life_span > life_span_) {
    if (indexed_data_storage_[idx] != nullptr) {
      IS_ENVOY_BUG(fmt::format("FilterStateAccessViolation: FilterState::setIndexedData<T> "
                               "called twice with "
                               "conflicting life_span on index: {}.",
                               idx));
      return;
    }
    maybeCreateParent(nullptr);
    parent_->setIndexedData(index, std::move(data), life_span, stream_sharing);
    return;
  }
  if (parent_ && parent_->hasIndexedData(index)) {
    IS_ENVOY_BUG(
        fmt::format("FilterStateAccessViolation: FilterState::setIndexedData<T> called twice with "
                    "conflicting life_span on index: {}.",
                    idx));
    return;
  }

  if (indexed_data_storage_[idx] == nullptr) {
    ++indexed_count_;
  }
  auto filter_object = std::make_unique<StoredObject>();
  filter_object->data_ = std::move(data);
  filter_object->stream_sharing_ = stream_sharing;
  indexed_data_storage_[idx] = std::move(filter_object);
}

const FilterState::Object*
FilterStateImpl::getIndexedDataReadOnlyGeneric(FilterStateIndex index) const {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return nullptr;
  }
  const auto& obj = indexed_data_storage_[idx];
  if (obj == nullptr) {
    if (parent_) {
      return parent_->getIndexedDataReadOnlyGeneric(index);
    }
    return nullptr;
  }
  return obj->data_.get();
}

FilterState::Object* FilterStateImpl::getIndexedDataMutableGeneric(FilterStateIndex index) {
  return getIndexedDataSharedMutableGeneric(index).get();
}

std::shared_ptr<FilterState::Object>
FilterStateImpl::getIndexedDataSharedMutableGeneric(FilterStateIndex index) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return nullptr;
  }
  const auto& obj = indexed_data_storage_[idx];
  if (obj == nullptr) {
    if (parent_) {
      return parent_->getIndexedDataSharedMutableGeneric(index);
    }
    return nullptr;
  }
  return obj->data_;
}

bool FilterStateImpl::hasIndexedData(FilterStateIndex index) const {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return false;
  }
  return indexed_data_storage_[idx] != nullptr || (parent_ && parent_->hasIndexedData(index));
}

} // namespace StreamInfo
} // namespace Envoy
