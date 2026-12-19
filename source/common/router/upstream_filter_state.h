#pragma once

#include <memory>

#include "envoy/stream_info/filter_state.h"

#include "source/common/stream_info/filter_state_impl.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {

/**
 * UpstreamFilterState provides a per-attempt FilterState overlay for upstream HTTP filters.
 *
 * - Reads check attempt-local FilterChain storage first (when uncommitted) and fall back to
 *   downstream_filter_state_ (downstream FilterChain -> shared Request -> downstream Connection).
 * - Pre-commit LifeSpan::FilterChain writes stage in local_filter_chain_state_ (which shares
 *   downstream_filter_state_'s Request/Connection ancestor chain for lifespan collision checks),
 *   so failed retry or hedged attempts discard FilterChain writes cleanly.
 * - LifeSpan::Request and >= LifeSpan::Connection writes check local_filter_chain_state_ for
 *   lifespan conflicts and delegate directly to downstream_filter_state_, sharing Request- and
 *   Connection-lifetime state across retries, hedges, internal redirects, and downstream filters.
 * - commitToDownstream() moves winning attempt-local FilterChain entries into
 *   downstream_filter_state_; once committed, all reads and writes delegate directly to
 *   downstream_filter_state_.
 */
class UpstreamFilterState : public StreamInfo::FilterState {
public:
  // downstream_filter_state must be non-null.
  explicit UpstreamFilterState(StreamInfo::FilterStateSharedPtr downstream_filter_state);

  // Moves attempt-local FilterChain entries into downstream_filter_state_ and delegates all
  // subsequent reads and writes directly to downstream_filter_state_.
  void commitToDownstream();

  bool committedToDownstream() const { return committed_; }

  // StreamInfo::FilterState
  // Note: stream_sharing is ignored on UpstreamFilterState because upstream transport socket
  // options and connection pool keys are finalized before the upstream HTTP filter chain is
  // created.
  void setData(
      absl::string_view data_name, std::shared_ptr<Object> data,
      StreamInfo::FilterState::LifeSpan life_span = StreamInfo::FilterState::LifeSpan::FilterChain,
      StreamInfo::StreamSharingMayImpactPooling stream_sharing =
          StreamInfo::StreamSharingMayImpactPooling::None) override;
  void clearData(absl::string_view data_name,
                 StreamInfo::FilterState::LifeSpan life_span =
                     StreamInfo::FilterState::LifeSpan::FilterChain) override;
  bool hasDataWithName(absl::string_view data_name) const override;
  const Object* getDataReadOnlyGeneric(absl::string_view data_name) const override;
  Object* getDataMutableGeneric(absl::string_view data_name) override;
  // Note: when adding an upstream filter, mutating a read-through downstream object in-place
  // mutates downstream state pre-commit; call setData() to isolate per-attempt state.
  std::shared_ptr<Object> getDataSharedMutableGeneric(absl::string_view data_name) override;
  bool hasDataAtOrAboveLifeSpan(StreamInfo::FilterState::LifeSpan life_span) const override;
  StreamInfo::FilterState::ObjectsPtr objectsSharedWithUpstreamConnection() const override;

  // Note: stream_sharing is ignored on UpstreamFilterState (see setData() above).
  using StreamInfo::FilterState::setIndexedData;
  void setIndexedData(
      StreamInfo::FilterStateIndex index, std::shared_ptr<Object> data,
      StreamInfo::FilterState::LifeSpan life_span = StreamInfo::FilterState::LifeSpan::FilterChain,
      StreamInfo::StreamSharingMayImpactPooling stream_sharing =
          StreamInfo::StreamSharingMayImpactPooling::None) override;
  void clearIndexedData(StreamInfo::FilterStateIndex index,
                        StreamInfo::FilterState::LifeSpan life_span =
                            StreamInfo::FilterState::LifeSpan::FilterChain) override;
  const Object* getIndexedDataReadOnlyGeneric(StreamInfo::FilterStateIndex index) const override;
  Object* getIndexedDataMutableGeneric(StreamInfo::FilterStateIndex index) override;
  std::shared_ptr<Object>
  getIndexedDataSharedMutableGeneric(StreamInfo::FilterStateIndex index) override;
  bool hasIndexedData(StreamInfo::FilterStateIndex index) const override;
  const Object* getIndexedDataReadOnlyCanonical(StreamInfo::FilterStateIndex index,
                                                bool& is_canonical) const override;
  Object* getIndexedDataMutableCanonical(StreamInfo::FilterStateIndex index,
                                         bool& is_canonical) override;

  StreamInfo::FilterState::LifeSpan lifeSpan() const override {
    return downstream_filter_state_->lifeSpan();
  }
  StreamInfo::FilterStateSharedPtr parent() const override {
    return downstream_filter_state_->parent();
  }

protected:
  void setIndexedDataGeneric(
      StreamInfo::FilterStateIndex index, std::shared_ptr<Object> data,
      StreamInfo::FilterState::LifeSpan life_span = StreamInfo::FilterState::LifeSpan::FilterChain,
      StreamInfo::StreamSharingMayImpactPooling stream_sharing =
          StreamInfo::StreamSharingMayImpactPooling::None) override;

private:
  void setIndexedDataImpl(StreamInfo::FilterStateIndex index, std::shared_ptr<Object> data,
                          bool is_canonical, StreamInfo::FilterState::LifeSpan life_span);

  StreamInfo::FilterStateSharedPtr downstream_filter_state_;
  StreamInfo::FilterStateImpl local_filter_chain_state_;
  bool committed_{false};
};

} // namespace Router
} // namespace Envoy
