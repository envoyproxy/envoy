#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/platform.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/network/address.h"
#include "envoy/upstream/upstream.h"

#include "source/common/common/assert.h"
#include "source/common/common/safe_memcpy.h"
#include "source/common/network/utility.h"
#include "source/common/upstream/upstream_impl.h"

#include "absl/base/attributes.h"
#include "absl/base/call_once.h"
#include "absl/container/flat_hash_map.h"
#include "absl/numeric/int128.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Upstream {

// Compact 24-byte binary IPv4/IPv6 + port lookup key (zero heap allocations).
struct OriginalDstIpPortKey {
  uint64_t hi{0};
  uint64_t lo{0};
  uint32_t scope_id{0};
  uint16_t port{0};
  uint8_t is_v6{0};
  uint8_t pad{0};

  static bool fromAddress(const Network::Address::Instance& addr,
                          std::optional<uint32_t> port_override,
                          OriginalDstIpPortKey& out) noexcept {
    // Fast path: single virtual call via sockAddr() avoids 5-6 virtual calls through Ip/Ipv4/Ipv6.
    if (const sockaddr* sa = addr.sockAddr(); sa != nullptr) {
      if (sa->sa_family == AF_INET) {
        sockaddr_in sin;
        safeMemcpyUnsafeSrc(&sin, sa);
        out.hi = 0;
        out.lo = sin.sin_addr.s_addr;
        out.scope_id = 0;
        out.port = static_cast<uint16_t>(port_override.value_or(ntohs(sin.sin_port)));
        out.is_v6 = 0;
        out.pad = 0;
        return true;
      }
      if (sa->sa_family == AF_INET6) {
        sockaddr_in6 sin6;
        safeMemcpyUnsafeSrc(&sin6, sa);
        absl::uint128 v6{0};
        safeMemcpyUnsafeSrc(&v6, &sin6.sin6_addr.s6_addr[0]);
        out.hi = absl::Uint128High64(v6);
        out.lo = absl::Uint128Low64(v6);
        out.scope_id = sin6.sin6_scope_id;
        out.port = static_cast<uint16_t>(port_override.value_or(ntohs(sin6.sin6_port)));
        out.is_v6 = 1;
        out.pad = 0;
        return true;
      }
      return false;
    }
    const Network::Address::Ip* ip = addr.ip();
    if (ip == nullptr) {
      return false;
    }
    out.port = static_cast<uint16_t>(port_override.value_or(ip->port()));
    if (ip->version() == Network::Address::IpVersion::v4) {
      out.hi = 0;
      out.lo = ip->ipv4()->address();
      out.scope_id = 0;
      out.is_v6 = 0;
    } else {
      const absl::uint128 v6 = ip->ipv6()->address();
      out.hi = absl::Uint128High64(v6);
      out.lo = absl::Uint128Low64(v6);
      out.scope_id = ip->ipv6()->scopeId();
      out.is_v6 = 1;
    }
    out.pad = 0;
    return true;
  }

  bool operator==(const OriginalDstIpPortKey& o) const noexcept {
    return lo == o.lo && port == o.port && hi == o.hi && scope_id == o.scope_id && is_v6 == o.is_v6;
  }
};

struct OriginalDstIpPortHash {
  size_t operator()(const OriginalDstIpPortKey& k) const noexcept {
    uint64_t h = k.lo ^ (static_cast<uint64_t>(k.port) << 32) ^
                 (static_cast<uint64_t>(k.is_v6) << 48) ^
                 (static_cast<uint64_t>(k.scope_id) * 0x9e3779b97f4a7c15ULL);
    h ^= k.hi;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return static_cast<size_t>(h);
  }
};

// Lightweight HostImplBase specialization for ORIGINAL_DST hosts.
// Avoids per-host locality/metadata/StatNameDynamicStorage allocations and transport-socket
// matcher lookups when using the cluster's default transport socket factory.
class OriginalDstHostImpl : public HostImplBase {
public:
  OriginalDstHostImpl(ClusterInfoConstSharedPtr cluster,
                      Network::Address::InstanceConstSharedPtr address,
                      Network::UpstreamTransportSocketFactory& default_socket_factory)
      : HostImplBase(
            /*initial_weight=*/1,
            envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(),
            envoy::config::core::v3::UNKNOWN),
        cluster_(std::move(cluster)), address_(std::move(address)),
        socket_factory_(default_socket_factory) {}

  static HostSharedPtr create(const ClusterInfoConstSharedPtr& cluster,
                              Network::Address::InstanceConstSharedPtr dst_host,
                              Network::UpstreamTransportSocketFactory& default_socket_factory,
                              std::optional<uint32_t> port_override = std::nullopt) {
    if (!dst_host || dst_host->ip() == nullptr || dst_host->networkNamespace().has_value()) {
      return nullptr;
    }
    if (port_override.has_value() && dst_host->ip()->port() != *port_override) {
      dst_host = Network::Utility::getAddressWithPort(*dst_host, *port_override);
    }
    return std::make_shared<OriginalDstHostImpl>(cluster, std::move(dst_host),
                                                 default_socket_factory);
  }

  // HostDescription
  bool canary() const override { return false; }
  void canary(bool) override {}
  MetadataConstSharedPtr metadata() const override { return nullptr; }
  std::size_t metadataHash() const override { return 0; }
  void metadata(MetadataConstSharedPtr) override {}
  const ClusterInfo& cluster() const override { return *cluster_; }
  bool canCreateConnection(Upstream::ResourcePriority priority) const override {
    if (stats_.cx_active_.value() >= cluster_->resourceManager(priority).maxConnectionsPerHost()) {
      return false;
    }
    return cluster_->resourceManager(priority).connections().canCreate();
  }
  Outlier::DetectorHostMonitor& outlierDetector() const override {
    static auto* null_det = new DetectorHostMonitorNullImpl();
    return *null_det;
  }
  void setOutlierDetector(Outlier::DetectorHostMonitorPtr&&) override {}
  HealthCheckHostMonitor& healthChecker() const override {
    static auto* null_hc = new HealthCheckHostMonitorNullImpl();
    return *null_hc;
  }
  void setHealthChecker(HealthCheckHostMonitorPtr&&) override {}
  const std::string& hostnameForHealthChecks() const override {
    static const std::string* empty = new std::string();
    return *empty;
  }
  const std::string& hostname() const override {
    absl::call_once(hostname_once_, [this]() {
      const std::string& cname = cluster_->name();
      const absl::string_view addr_sv = address_->asStringView();
      hostname_.reserve(cname.size() + addr_sv.size());
      hostname_.append(cname);
      hostname_.append(addr_sv);
    });
    return hostname_;
  }
  absl::string_view observabilityName() const override { return address_->asStringView(); }
  Network::UpstreamTransportSocketFactory& transportSocketFactory() const override {
    return socket_factory_;
  }
  Network::Address::InstanceConstSharedPtr address() const override { return address_; }
  SharedConstAddressVector addressListOrNull() const override { return nullptr; }
  HostStats& stats() const override { return stats_; }
  LoadMetricStats& loadMetricStats() const override {
    static auto* null_lms = new NullLoadMetricStats();
    return *null_lms;
  }
  const envoy::config::core::v3::Locality& locality() const override {
    return envoy::config::core::v3::Locality::default_instance();
  }
  const MetadataConstSharedPtr localityMetadata() const override { return nullptr; }
  Stats::StatName localityZoneStatName() const override { return {}; }
  Network::Address::InstanceConstSharedPtr healthCheckAddress() const override { return address_; }
  Network::Address::InstanceConstSharedPtr orcaReportingAddress() const override {
    return address_;
  }
  uint32_t priority() const override { return 0; }
  void priority(uint32_t) override {}
  std::optional<MonotonicTime> lastHcPassTime() const override { return std::nullopt; }
  void setLastHcPassTime(MonotonicTime) override {}
  Network::UpstreamTransportSocketFactory& resolveTransportSocketFactory(
      const Network::Address::InstanceConstSharedPtr&,
      const envoy::config::core::v3::Metadata* metadata,
      Network::TransportSocketOptionsConstSharedPtr transport_socket_options) const override {
    auto match =
        cluster_->transportSocketMatcher().resolve(metadata, nullptr, transport_socket_options);
    match.stats_.total_match_count_.inc();
    return match.factory_;
  }
  void addLbPolicyData(HostLbPolicyDataPtr) override {}
  size_t lbPolicyDataCount() const override { return 0; }
  OptRef<HostLbPolicyData> lbPolicyDataAt(size_t) const override { return {}; }

protected:
  SharedConstAddressVector sortedAddressListOrNull() const override { return nullptr; }

private:
  class NullLoadMetricStats : public LoadMetricStats {
  public:
    void add(const absl::string_view, double) override {}
    StatMapPtr latch() override { return nullptr; }
  };

  ClusterInfoConstSharedPtr cluster_;
  Network::Address::InstanceConstSharedPtr address_;
  Network::UpstreamTransportSocketFactory& socket_factory_;
  mutable HostStats stats_;
  mutable absl::once_flag hostname_once_;
  mutable std::string hostname_;
};

// Per-worker host table for ORIGINAL_DST clusters. The number of hosts is not bounded: a host is
// removed only by sweepIdle(), once it has not been looked up for a full sweep pass and no
// connection pool references it (`host->used()`). A lookup touches only the hash table slot.
class WorkerLocalHostCache {
public:
  ABSL_ATTRIBUTE_ALWAYS_INLINE HostSharedPtr lookup(const OriginalDstIpPortKey& key) noexcept {
    auto it = map_.find(key);
    if (it == map_.end()) {
      return nullptr;
    }
    it->second.recently_used = true;
    return it->second.host;
  }

  // Adds a host for a key that is not present.
  void insert(const OriginalDstIpPortKey& key, HostSharedPtr host) {
    const bool inserted = map_.try_emplace(key, Entry{std::move(host), true}).second;
    ASSERT(inserted);
    if (inserted) {
      keys_.push_back(key);
    }
  }

  // Inspects up to `budget` hosts and stops at the end of a pass over the table, so that a host is
  // inspected at most once per call. A host that was looked up since it was last inspected is
  // unmarked and kept; otherwise it is removed unless a connection pool references it. Returns
  // the number of hosts removed.
  size_t sweepIdle(size_t budget) {
    size_t removed = 0;
    for (; budget > 0 && sweep_pos_ < keys_.size(); --budget) {
      auto it = map_.find(keys_[sweep_pos_]);
      ASSERT(it != map_.end());
      Entry& entry = it->second;
      if (entry.recently_used) {
        entry.recently_used = false;
        ++sweep_pos_;
      } else if (entry.host->used()) {
        ++sweep_pos_;
      } else {
        map_.erase(it);
        // Move the last key, which has not been inspected in this pass, into the vacated position.
        keys_[sweep_pos_] = keys_.back();
        keys_.pop_back();
        ++removed;
      }
    }
    if (sweep_pos_ >= keys_.size()) {
      sweep_pos_ = 0;
    }
    return removed;
  }

  // Invokes `callback` on a snapshot of the hosts, so that the callback may re-enter lookup() and
  // insert().
  void forEachHost(const std::function<void(const HostSharedPtr&)>& callback) const {
    std::vector<HostSharedPtr> hosts;
    hosts.reserve(map_.size());
    for (const auto& [key, entry] : map_) {
      hosts.push_back(entry.host);
    }
    for (const HostSharedPtr& host : hosts) {
      callback(host);
    }
  }

  size_t size() const noexcept { return map_.size(); }

private:
  struct Entry {
    HostSharedPtr host;
    // Set by lookup(), cleared by sweepIdle().
    bool recently_used;
  };

  absl::flat_hash_map<OriginalDstIpPortKey, Entry, OriginalDstIpPortHash> map_;
  // The keys of `map_` in sweep order. A sweep pass is split across calls and cannot hold a
  // `map_` iterator between them.
  std::vector<OriginalDstIpPortKey> keys_;
  size_t sweep_pos_{0};
};

} // namespace Upstream
} // namespace Envoy
