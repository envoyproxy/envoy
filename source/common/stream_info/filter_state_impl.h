#pragma once

#include <array>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "envoy/stream_info/filter_state.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace StreamInfo {

class FilterStateImpl : public FilterState {
public:
  FilterStateImpl(FilterState::LifeSpan life_span) : life_span_(life_span) {}

  /**
   * @param ancestor a std::shared_ptr storing an already created ancestor. If ancestor is
   * nullptr then the parent will be created lazily.
   * NOTE: ancestor may be the parent or a grandparent or even further up of the chain. It
   * may be different from the immediate parent.
   * @param life_span the life span this is handling.
   */
  FilterStateImpl(FilterStateSharedPtr ancestor, FilterState::LifeSpan life_span)
      : life_span_(life_span) {
    // If ancestor is nullptr, we will create the parent lazily, otherwise we will create
    // the parent immediately.
    if (ancestor != nullptr) {
      maybeCreateParent(std::move(ancestor));
    }
  }

  // FilterState
  void setData(
      absl::string_view data_name, std::shared_ptr<Object> data,
      FilterState::LifeSpan life_span = FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) override;
  void clearData(absl::string_view data_name,
                 FilterState::LifeSpan life_span = FilterState::LifeSpan::FilterChain) override;
  bool hasDataWithName(absl::string_view) const override;
  const Object* getDataReadOnlyGeneric(absl::string_view data_name) const override;
  Object* getDataMutableGeneric(absl::string_view data_name) override;
  std::shared_ptr<Object> getDataSharedMutableGeneric(absl::string_view data_name) override;
  bool hasDataAtOrAboveLifeSpan(FilterState::LifeSpan life_span) const override;
  FilterState::ObjectsPtr objectsSharedWithUpstreamConnection() const override;

  using FilterState::setIndexedData;
  void setIndexedData(
      FilterStateIndex index, std::shared_ptr<Object> data,
      FilterState::LifeSpan life_span = FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) override;
  void
  clearIndexedData(FilterStateIndex index,
                   FilterState::LifeSpan life_span = FilterState::LifeSpan::FilterChain) override;
  const Object* getIndexedDataReadOnlyGeneric(FilterStateIndex index) const override;
  Object* getIndexedDataMutableGeneric(FilterStateIndex index) override;
  std::shared_ptr<Object> getIndexedDataSharedMutableGeneric(FilterStateIndex index) override;
  bool hasIndexedData(FilterStateIndex index) const override;
  const Object* getIndexedDataReadOnlyCanonical(FilterStateIndex index,
                                                bool& is_canonical) const override;
  Object* getIndexedDataMutableCanonical(FilterStateIndex index, bool& is_canonical) override;

  FilterState::LifeSpan lifeSpan() const override { return life_span_; }
  FilterStateSharedPtr parent() const override { return parent_; }

  // Ensures parent_ is materialized (if life_span_ < TopSpan) and returns it.
  FilterStateSharedPtr ensureParent();

  // Returns true if this instance directly stores any string or indexed entries (without checking
  // parent_).
  bool hasLocalData() const { return !data_storage_.empty() || indexed_count_ > 0; }

  // Local-only lookup helpers (without traversing parent_) returning std::nullopt when absent.
  bool hasLocalDataWithName(absl::string_view data_name) const;
  bool hasLocalIndexedData(FilterStateIndex index) const;
  std::optional<const Object*> getLocalDataReadOnlyGeneric(absl::string_view data_name) const;
  std::optional<std::shared_ptr<Object>>
  getLocalDataSharedMutableGeneric(absl::string_view data_name);
  std::optional<const Object*> getLocalIndexedDataReadOnlyGeneric(FilterStateIndex index) const;
  std::optional<std::shared_ptr<Object>>
  getLocalIndexedDataSharedMutableGeneric(FilterStateIndex index);
  std::optional<const Object*> getLocalIndexedDataReadOnlyCanonical(FilterStateIndex index,
                                                                    bool& is_canonical) const;
  std::optional<Object*> getLocalIndexedDataMutableCanonical(FilterStateIndex index,
                                                             bool& is_canonical);

  // Moves all entries stored directly on this instance into target via target.setData() and
  // target.setIndexedData()/setIndexedDataGeneric() (preserving canonical indexed status). Empties
  // local storage before mutating target so re-entrant callbacks from overwritten destructors
  // observe an already-emptied local state.
  void moveLocalInto(FilterState& target);

protected:
  void setIndexedDataGeneric(
      FilterStateIndex index, std::shared_ptr<Object> data,
      FilterState::LifeSpan life_span = FilterState::LifeSpan::FilterChain,
      StreamSharingMayImpactPooling stream_sharing = StreamSharingMayImpactPooling::None) override;

private:
  // This only checks the local data_storage_ for data_name existence.
  bool hasDataWithNameInternally(absl::string_view data_name) const;
  void maybeCreateParent(FilterStateSharedPtr ancestor);
  void storeIndexedData(FilterStateIndex index, std::shared_ptr<Object>&& data, bool is_canonical,
                        FilterState::LifeSpan life_span,
                        StreamSharingMayImpactPooling stream_sharing);

  struct StoredObject {
    std::shared_ptr<Object> data_;
    StreamSharingMayImpactPooling stream_sharing_{StreamSharingMayImpactPooling::None};
    bool is_canonical_{false};
  };

  const StoredObject* findLocalObject(absl::string_view data_name) const;
  const StoredObject* findLocalIndexedObject(FilterStateIndex index) const;

  FilterStateSharedPtr parent_{};
  const FilterState::LifeSpan life_span_;
  absl::flat_hash_map<std::string, StoredObject> data_storage_;
  uint32_t indexed_count_{0};
  std::array<std::unique_ptr<StoredObject>, FilterStateIndexCount> indexed_data_storage_{};
};

} // namespace StreamInfo
} // namespace Envoy
