#pragma once

#include <optional>
#include <string>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/typed_metadata.h"
#include "envoy/extensions/matching/common_inputs/transport_socket/v3/transport_socket_inputs.pb.h"
#include "envoy/matcher/matcher.h"
#include "envoy/network/address.h"
#include "envoy/network/connection.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/transport_socket_config.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats_macros.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/upstream/host_description.h"
#include "envoy/upstream/transport_socket_matching_data.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/logger.h"
#include "source/common/config/metadata.h"
#include "source/common/config/well_known_names.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/matching/common_inputs/transport_socket/config.h"
#include "source/server/generic_factory_context.h"

#include "absl/container/flat_hash_map.h"
#include "xds/type/matcher/v3/matcher.pb.h"

namespace Envoy {
namespace Upstream {

// Action factory context for transport socket name actions - using the server factory context.
using TransportSocketActionFactoryContext = Server::Configuration::ServerFactoryContext;

#define ALL_TRANSPORT_SOCKET_REUSE_STATS(COUNTER) COUNTER(transport_socket_match_reused)

/**
 * The stats for transport socket factory reuse across cluster updates.
 */
struct TransportSocketReuseStats {
  ALL_TRANSPORT_SOCKET_REUSE_STATS(GENERATE_COUNTER_STRUCT)
};

class TransportSocketMatcherImpl : public Logger::Loggable<Logger::Id::upstream>,
                                   public TransportSocketMatcher {
public:
  static absl::StatusOr<std::unique_ptr<TransportSocketMatcherImpl>> create(
      const Protobuf::RepeatedPtrField<envoy::config::cluster::v3::Cluster::TransportSocketMatch>&
          socket_matches,
      Server::Configuration::TransportSocketFactoryContext& factory_context,
      Network::UpstreamTransportSocketFactoryPtr& default_factory, Stats::Scope& stats_scope);

  // When `previous` is set with the same `reuse_key` and
  // envoy.reloadable_features.reuse_unchanged_transport_socket_factories is enabled, each named
  // match whose transport_socket config equals the one in `previous` reuses the factory already
  // built there instead of building a new one.
  static absl::StatusOr<std::unique_ptr<TransportSocketMatcherImpl>> create(
      const Protobuf::RepeatedPtrField<envoy::config::cluster::v3::Cluster::TransportSocketMatch>&
          socket_matches,
      OptRef<const xds::type::matcher::v3::Matcher> transport_socket_matcher,
      Server::Configuration::TransportSocketFactoryContext& factory_context,
      Network::UpstreamTransportSocketFactoryPtr& default_factory, Stats::Scope& stats_scope,
      const TransportSocketMatcherImpl* previous = nullptr, uint64_t reuse_key = 0);

  // A hash of the cluster config apart from its transport socket matches and endpoints, so match
  // factories are reused only when nothing else in the cluster changed.
  static uint64_t reuseKey(const envoy::config::cluster::v3::Cluster& cluster);

  using SharedTransportSocketFactory = std::shared_ptr<Network::UpstreamTransportSocketFactory>;

  struct FactoryMatch {
    FactoryMatch(std::string match_name, SharedTransportSocketFactory socket_factory,
                 TransportSocketMatchStats match_stats)
        : name(std::move(match_name)), factory(std::move(socket_factory)), stats(match_stats) {}
    const std::string name;
    SharedTransportSocketFactory factory;
    Config::Metadata::LabelSet label_set;
    mutable TransportSocketMatchStats stats;
  };

  MatchData resolve(const envoy::config::core::v3::Metadata* endpoint_metadata,
                    const envoy::config::core::v3::Metadata* locality_metadata,
                    Network::TransportSocketOptionsConstSharedPtr transport_socket_options =
                        nullptr) const override;

  bool allMatchesSupportAlpn() const override {
    if (!default_match_.factory->supportsAlpn()) {
      return false;
    }
    for (const auto& match : matches_) {
      if (!match.factory->supportsAlpn()) {
        return false;
      }
    }
    // Also check transport sockets in the matcher-based map.
    for (const auto& [name, factory] : transport_sockets_by_name_) {
      if (!factory->supportsAlpn()) {
        return false;
      }
    }
    return true;
  }

  bool usesFilterState() const override { return uses_filter_state_; }

  std::vector<absl::string_view> matchNames() const override {
    std::vector<absl::string_view> names;
    names.reserve(matches_.size() + transport_sockets_by_name_.size());
    for (const auto& match : matches_) {
      names.push_back(match.name);
    }
    // Matcher-based selection keeps its transport sockets keyed by name.
    for (const auto& [name, factory] : transport_sockets_by_name_) {
      names.push_back(name);
    }
    return names;
  }

protected:
  TransportSocketMatcherImpl(
      const Protobuf::RepeatedPtrField<envoy::config::cluster::v3::Cluster::TransportSocketMatch>&
          socket_matches,
      Server::Configuration::TransportSocketFactoryContext& factory_context,
      Network::UpstreamTransportSocketFactoryPtr& default_factory, Stats::Scope& stats_scope,
      absl::Status& creation_status);

  TransportSocketMatcherImpl(
      const Protobuf::RepeatedPtrField<envoy::config::cluster::v3::Cluster::TransportSocketMatch>&
          socket_matches,
      OptRef<const xds::type::matcher::v3::Matcher> transport_socket_matcher,
      Server::Configuration::TransportSocketFactoryContext& factory_context,
      Network::UpstreamTransportSocketFactoryPtr& default_factory, Stats::Scope& stats_scope,
      const TransportSocketMatcherImpl* previous, uint64_t reuse_key,
      absl::Status& creation_status);

  TransportSocketMatchStats generateStats(absl::string_view name) const;

private:
  // A match factory that a later version of the cluster may reuse. It owns the factory context
  // and its own child of the cluster's stats scope, since the factory holds references to both
  // and may outlive the matcher and cluster that built it. The context's init manager belongs to
  // the building cluster; secret providers only use it at construction, and later secret updates
  // reach the factory through its own callbacks.
  struct ReusableFactory {
    envoy::config::core::v3::TransportSocket config;
    Stats::ScopeSharedPtr scope;
    std::unique_ptr<Server::GenericFactoryContextImpl> context;
    Network::UpstreamTransportSocketFactoryPtr factory;
  };
  using ReusableFactorySharedPtr = std::shared_ptr<const ReusableFactory>;

  absl::StatusOr<SharedTransportSocketFactory>
  createMatchFactory(const envoy::config::cluster::v3::Cluster::TransportSocketMatch& socket_match,
                     Server::Configuration::TransportSocketFactoryContext& factory_context,
                     const TransportSocketMatcherImpl* previous);

  /**
   * Resolve the transport socket configuration using the matcher if available.
   * @param endpoint_metadata the metadata of the given host.
   * @param locality_metadata the metadata of the host's locality.
   * @param transport_socket_options optional transport socket options from downstream connection.
   * @return the match information of the transport socket selected.
   */
  MatchData
  resolveUsingMatcher(const envoy::config::core::v3::Metadata* endpoint_metadata,
                      const envoy::config::core::v3::Metadata* locality_metadata,
                      Network::TransportSocketOptionsConstSharedPtr transport_socket_options) const;

  /**
   * Setup legacy metadata-based socket matches.
   * @param socket_matches the socket matches configuration.
   * @param factory_context the factory context.
   * @param creation_status reference to store creation status.
   */
  void setupLegacySocketMatches(
      const Protobuf::RepeatedPtrField<envoy::config::cluster::v3::Cluster::TransportSocketMatch>&
          socket_matches,
      Server::Configuration::TransportSocketFactoryContext& factory_context,
      const TransportSocketMatcherImpl* previous, absl::Status& creation_status);

  /**
   * Setup transport socket matcher based on the provided configuration.
   * @param transport_socket_matcher the matcher configuration.
   * @param socket_matches the socket matches configuration.
   * @param factory_context the factory context.
   * @param creation_status reference to store creation status.
   */
  void setupTransportSocketMatcher(
      const xds::type::matcher::v3::Matcher& transport_socket_matcher,
      const Protobuf::RepeatedPtrField<envoy::config::cluster::v3::Cluster::TransportSocketMatch>&
          socket_matches,
      Server::Configuration::TransportSocketFactoryContext& factory_context,
      const TransportSocketMatcherImpl* previous, absl::Status& creation_status);

  Stats::Scope& stats_scope_;
  // Whether the stats are named transport_socket.<name>.match_total with the name as a tag,
  // rather than the legacy <name>.total_match_count. Must be initialized before default_match_.
  const bool transport_socket_stat_names_;
  const bool reuse_factories_;
  const uint64_t reuse_key_;
  // Populated only when reuse_factories_ is true. Keyed by match name.
  absl::flat_hash_map<std::string, ReusableFactorySharedPtr> reusable_factories_;
  // Set only when reuse_factories_ is true and the cluster has matches.
  std::optional<TransportSocketReuseStats> reuse_stats_;
  FactoryMatch default_match_;
  std::vector<FactoryMatch> matches_;

  // Matcher-based transport socket selection.
  using TransportSocketsByName = absl::flat_hash_map<std::string, SharedTransportSocketFactory>;
  TransportSocketsByName transport_sockets_by_name_;
  // Pre-generated stats for matcher-selected transport sockets keyed by name.
  // Stats are created at config time to avoid calling generateStats() in the hot path.
  // Mutable because stats counters need to be incremented in the const resolve() method.
  mutable absl::flat_hash_map<std::string, TransportSocketMatchStats> matcher_stats_by_name_;
  std::unique_ptr<Matcher::MatchTree<Upstream::TransportSocketMatchingData>> matcher_;
  bool uses_filter_state_{false};
};

// Import action classes from the extension.
using TransportSocketNameAction =
    Extensions::Matching::CommonInputs::TransportSocket::TransportSocketNameAction;

} // namespace Upstream
} // namespace Envoy
