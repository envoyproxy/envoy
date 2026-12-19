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
#define GENERATE_NAMES(enum_val, string_val, obj_type) string_val,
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
  const auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    storeIndexedData(index.value(), std::move(data), /*is_canonical=*/false, life_span,
                     stream_sharing);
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

  // Replace all fields before destroying the previous object in case its destructor re-enters.
  std::exchange(data_storage_[data_name], StoredObject{std::move(data), stream_sharing});
}

void FilterStateImpl::clearData(absl::string_view data_name, FilterState::LifeSpan life_span) {
  auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    clearIndexedData(index.value(), life_span);
    return;
  }
  if (life_span > life_span_) {
    if (parent_ != nullptr) {
      parent_->clearData(data_name, life_span);
    }
    return;
  }
  // Extract before destruction so the stored object is destroyed after the map update completes.
  auto node = data_storage_.extract(data_name);
}

bool FilterStateImpl::hasDataWithName(absl::string_view data_name) const {
  const auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    return hasIndexedData(index.value());
  }
  return hasDataWithNameInternally(data_name) || (parent_ && parent_->hasDataWithName(data_name));
}

const FilterState::Object*
FilterStateImpl::getDataReadOnlyGeneric(absl::string_view data_name) const {
  const auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    return getIndexedDataReadOnlyGeneric(index.value());
  }
  if (!data_storage_.empty()) {
    const auto it = data_storage_.find(data_name);
    if (it != data_storage_.end()) {
      return it->second.data_.get();
    }
  }
  if (parent_) {
    return parent_->getDataReadOnlyGeneric(data_name);
  }
  return nullptr;
}

FilterState::Object* FilterStateImpl::getDataMutableGeneric(absl::string_view data_name) {
  return getDataSharedMutableGeneric(data_name).get();
}

std::shared_ptr<FilterState::Object>
FilterStateImpl::getDataSharedMutableGeneric(absl::string_view data_name) {
  const auto index = FilterState::nameToIndex(data_name);
  if (index.has_value()) {
    return getIndexedDataSharedMutableGeneric(index.value());
  }
  if (!data_storage_.empty()) {
    const auto it = data_storage_.find(data_name);
    if (it != data_storage_.end()) {
      return it->second.data_;
    }
  }
  if (parent_) {
    return parent_->getDataSharedMutableGeneric(data_name);
  }
  return nullptr;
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

FilterStateSharedPtr FilterStateImpl::ensureParent() {
  maybeCreateParent(nullptr);
  return parent_;
}

const FilterStateImpl::StoredObject*
FilterStateImpl::findLocalObject(absl::string_view data_name) const {
  if (const auto index = FilterState::nameToIndex(data_name); index.has_value()) {
    return findLocalIndexedObject(index.value());
  }
  const auto it = data_storage_.find(data_name);
  return it != data_storage_.end() ? &it->second : nullptr;
}

const FilterStateImpl::StoredObject*
FilterStateImpl::findLocalIndexedObject(FilterStateIndex index) const {
  const size_t idx = static_cast<size_t>(index);
  return idx < FilterStateIndexCount ? indexed_data_storage_[idx].get() : nullptr;
}

bool FilterStateImpl::hasLocalDataWithName(absl::string_view data_name) const {
  return findLocalObject(data_name) != nullptr;
}

bool FilterStateImpl::hasLocalIndexedData(FilterStateIndex index) const {
  return findLocalIndexedObject(index) != nullptr;
}

std::optional<const FilterState::Object*>
FilterStateImpl::getLocalDataReadOnlyGeneric(absl::string_view data_name) const {
  const auto* obj = findLocalObject(data_name);
  return obj != nullptr ? std::optional<const Object*>(obj->data_.get()) : std::nullopt;
}

std::optional<std::shared_ptr<FilterState::Object>>
FilterStateImpl::getLocalDataSharedMutableGeneric(absl::string_view data_name) {
  const auto* obj = findLocalObject(data_name);
  return obj != nullptr ? std::optional<std::shared_ptr<Object>>(obj->data_) : std::nullopt;
}

std::optional<const FilterState::Object*>
FilterStateImpl::getLocalIndexedDataReadOnlyGeneric(FilterStateIndex index) const {
  const auto* obj = findLocalIndexedObject(index);
  return obj != nullptr ? std::optional<const Object*>(obj->data_.get()) : std::nullopt;
}

std::optional<std::shared_ptr<FilterState::Object>>
FilterStateImpl::getLocalIndexedDataSharedMutableGeneric(FilterStateIndex index) {
  const auto* obj = findLocalIndexedObject(index);
  return obj != nullptr ? std::optional<std::shared_ptr<Object>>(obj->data_) : std::nullopt;
}

std::optional<const FilterState::Object*>
FilterStateImpl::getLocalIndexedDataReadOnlyCanonical(FilterStateIndex index,
                                                      bool& is_canonical) const {
  const auto* obj = findLocalIndexedObject(index);
  if (obj == nullptr) {
    return std::nullopt;
  }
  is_canonical = obj->is_canonical_;
  return obj->data_.get();
}

std::optional<FilterState::Object*>
FilterStateImpl::getLocalIndexedDataMutableCanonical(FilterStateIndex index, bool& is_canonical) {
  const auto* obj = findLocalIndexedObject(index);
  if (obj == nullptr) {
    return std::nullopt;
  }
  is_canonical = obj->is_canonical_;
  return obj->data_.get();
}

void FilterStateImpl::moveLocalInto(FilterState& target) {
  if (&target == this) {
    return;
  }
  const bool has_string_data = !data_storage_.empty();
  const bool has_indexed_data = indexed_count_ > 0;
  if (!has_string_data && !has_indexed_data) {
    return;
  }
  auto local_data = has_string_data ? std::exchange(data_storage_, {})
                                    : absl::flat_hash_map<std::string, StoredObject>{};
  auto local_indexed = has_indexed_data
                           ? std::exchange(indexed_data_storage_, {})
                           : std::array<std::unique_ptr<StoredObject>, FilterStateIndexCount>{};
  indexed_count_ = 0;

  for (auto& [name, obj] : local_data) {
    target.setData(name, std::move(obj.data_), life_span_, obj.stream_sharing_);
  }
  if (has_indexed_data) {
    for (size_t i = 0; i < FilterStateIndexCount; ++i) {
      if (auto& obj = local_indexed[i]; obj != nullptr) {
        const auto index = static_cast<FilterStateIndex>(i);
        if (obj->is_canonical_) {
          target.setIndexedDataGeneric(index, std::move(obj->data_), life_span_,
                                       obj->stream_sharing_);
        } else {
          target.setIndexedData(index, std::move(obj->data_), life_span_, obj->stream_sharing_);
        }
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
  storeIndexedData(index, std::move(data), /*is_canonical=*/false, life_span, stream_sharing);
}

void FilterStateImpl::setIndexedDataGeneric(FilterStateIndex index, std::shared_ptr<Object> data,
                                            FilterState::LifeSpan life_span,
                                            StreamSharingMayImpactPooling stream_sharing) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return;
  }
  const bool is_canonical = data != nullptr;
  storeIndexedData(index, std::move(data), is_canonical, life_span, stream_sharing);
}

void FilterStateImpl::storeIndexedData(FilterStateIndex index, std::shared_ptr<Object>&& data,
                                       bool is_canonical, FilterState::LifeSpan life_span,
                                       StreamSharingMayImpactPooling stream_sharing) {
  const size_t idx = static_cast<size_t>(index);
  if (life_span > life_span_) {
    if (indexed_data_storage_[idx] != nullptr) {
      IS_ENVOY_BUG(fmt::format("FilterStateAccessViolation: FilterState::setIndexedData<T> "
                               "called twice with "
                               "conflicting life_span on index: {}.",
                               idx));
      return;
    }
    maybeCreateParent(nullptr);
    if (is_canonical) {
      parent_->setIndexedDataGeneric(index, std::move(data), life_span, stream_sharing);
    } else {
      parent_->setIndexedData(index, std::move(data), life_span, stream_sharing);
    }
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
    indexed_data_storage_[idx] =
        std::make_unique<StoredObject>(StoredObject{std::move(data), stream_sharing, is_canonical});
    return;
  }
  // Replace all fields before destroying the previous object so a re-entrant destructor cannot
  // observe a stale is_canonical_ flag paired with the new data_ pointer.
  std::exchange(*indexed_data_storage_[idx],
                StoredObject{std::move(data), stream_sharing, is_canonical});
}

void FilterStateImpl::clearIndexedData(FilterStateIndex index, FilterState::LifeSpan life_span) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return;
  }
  if (life_span > life_span_) {
    if (parent_ != nullptr) {
      parent_->clearIndexedData(index, life_span);
    }
    return;
  }
  if (indexed_data_storage_[idx] != nullptr) {
    // Decrement and clear slot before destroying the object in case its destructor re-enters.
    --indexed_count_;
    auto removed = std::move(indexed_data_storage_[idx]);
  }
}

const FilterState::Object*
FilterStateImpl::getIndexedDataReadOnlyGeneric(FilterStateIndex index) const {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return nullptr;
  }
  if (const auto& obj = indexed_data_storage_[idx]; obj != nullptr) {
    return obj->data_.get();
  }
  if (parent_) {
    return parent_->getIndexedDataReadOnlyGeneric(index);
  }
  return nullptr;
}

FilterState::Object* FilterStateImpl::getIndexedDataMutableGeneric(FilterStateIndex index) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return nullptr;
  }
  if (const auto& obj = indexed_data_storage_[idx]; obj != nullptr) {
    return obj->data_.get();
  }
  if (parent_) {
    return parent_->getIndexedDataMutableGeneric(index);
  }
  return nullptr;
}

std::shared_ptr<FilterState::Object>
FilterStateImpl::getIndexedDataSharedMutableGeneric(FilterStateIndex index) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return nullptr;
  }
  if (const auto& obj = indexed_data_storage_[idx]; obj != nullptr) {
    return obj->data_;
  }
  if (parent_) {
    return parent_->getIndexedDataSharedMutableGeneric(index);
  }
  return nullptr;
}

bool FilterStateImpl::hasIndexedData(FilterStateIndex index) const {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    return false;
  }
  return indexed_data_storage_[idx] != nullptr || (parent_ && parent_->hasIndexedData(index));
}

const FilterState::Object*
FilterStateImpl::getIndexedDataReadOnlyCanonical(FilterStateIndex index, bool& is_canonical) const {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    is_canonical = false;
    return nullptr;
  }
  if (const auto& obj = indexed_data_storage_[idx]; obj != nullptr) {
    is_canonical = obj->is_canonical_;
    return obj->data_.get();
  }
  if (parent_) {
    return parent_->getIndexedDataReadOnlyCanonical(index, is_canonical);
  }
  is_canonical = false;
  return nullptr;
}

FilterState::Object* FilterStateImpl::getIndexedDataMutableCanonical(FilterStateIndex index,
                                                                     bool& is_canonical) {
  const size_t idx = static_cast<size_t>(index);
  if (idx >= FilterStateIndexCount) {
    is_canonical = false;
    return nullptr;
  }
  if (const auto& obj = indexed_data_storage_[idx]; obj != nullptr) {
    is_canonical = obj->is_canonical_;
    return obj->data_.get();
  }
  if (parent_) {
    return parent_->getIndexedDataMutableCanonical(index, is_canonical);
  }
  is_canonical = false;
  return nullptr;
}

} // namespace StreamInfo
} // namespace Envoy
