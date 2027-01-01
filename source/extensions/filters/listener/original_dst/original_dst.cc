#include "source/extensions/filters/listener/original_dst/original_dst.h"

#include <cerrno>

#include "envoy/network/listen_socket.h"
#include "envoy/stream_info/uint32_accessor.h"

#include "source/common/common/assert.h"
#include "source/common/common/utility.h"
#include "source/common/config/metadata.h"
#include "source/common/network/filter_state_dst_address.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/upstream_socket_options_filter_state.h"
#include "source/common/network/utility.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace OriginalDst {

FilterConfig::FilterConfig(Stats::Scope& scope)
    : stats_{ALL_ORIGINAL_DST_STATS(POOL_COUNTER_PREFIX(scope, "original_dst."))} {}

Network::Utility::OriginalDstLookup OriginalDstFilter::lookupOriginalDst(Network::Socket& sock) {
  return Network::Utility::lookupOriginalDst(sock);
}

void OriginalDstFilter::recordLookup(const Network::Utility::OriginalDstLookup& lookup) {
  const OriginalDstStats& stats = config_->stats();
  if (lookup.address == nullptr) {
    // The errno comes from the failed lookup itself. `ENOENT` means that no connection tracking
    // entry matches the connection, such as in a network namespace that tracks no connections,
    // and `ENOPROTOOPT` that nothing serves the option, such as on a host without connection
    // tracking.
    if (lookup.lookup_errno == ENOENT) {
      stats.lookup_not_found_.inc();
    } else if (lookup.lookup_errno == ENOPROTOOPT) {
      stats.lookup_not_supported_.inc();
    } else {
      if (lookup.lookup_errno == 0) {
        ENVOY_LOG(debug, "original_dst: lookup returned an address that could not be read");
      } else {
        ENVOY_LOG(debug, "original_dst: lookup failed with errno {}: {}", lookup.lookup_errno,
                  errorDetails(lookup.lookup_errno));
      }
      stats.lookup_error_.inc();
    }
  } else if (lookup.transparent) {
    stats.lookup_transparent_fallback_.inc();
  } else {
    stats.lookup_success_.inc();
  }
}

Network::FilterStatus OriginalDstFilter::onAccept(Network::ListenerFilterCallbacks& cb) {
  ENVOY_LOG(trace, "original_dst: new connection accepted");
  Network::ConnectionSocket& socket = cb.socket();

  switch (socket.addressType()) {
  case Network::Address::Type::Ip: {
    const Network::Utility::OriginalDstLookup lookup = lookupOriginalDst(socket);
    recordLookup(lookup);
    const Network::Address::InstanceConstSharedPtr& original_local_address = lookup.address;
    // A listener that has the use_original_dst flag set to true can still receive
    // connections that are NOT redirected using iptables. If a connection was not redirected,
    // the address the lookup returns matches the local address of the new socket.
    // In this case the listener handles the connection directly and does not hand it off.
    if (original_local_address) {
#ifdef WIN32
      // See how to perform bind or connect redirection here:
      // https://docs.microsoft.com/en-us/windows-hardware/drivers/network/using-bind-or-connect-redirection
      if constexpr (Platform::win32SupportsOriginalDestination()) {
        if (traffic_direction_ == envoy::config::core::v3::OUTBOUND) {
          ENVOY_LOG(debug, "[Windows] Querying for redirect record for outbound listener");
          auto redirect_records = std::make_shared<Network::Win32RedirectRecords>();
          auto status = socket.ioctl(SIO_QUERY_WFP_CONNECTION_REDIRECT_RECORDS, NULL, 0,
                                     redirect_records->buf_, sizeof(redirect_records->buf_),
                                     &redirect_records->buf_size_);
          if (status.return_value_ != 0) {
            ENVOY_LOG(debug,
                      "closing connection: cannot broker connection to original destination "
                      "[Query redirect record failed] with error {}",
                      status.errno_);
            return Network::FilterStatus::StopIteration;
          }

          StreamInfo::FilterState& filter_state = cb.filterState();
          auto has_options = filter_state.hasData<Network::UpstreamSocketOptionsFilterState>(
              Network::UpstreamSocketOptionsFilterState::key());
          if (!has_options) {
            filter_state.setData(Network::UpstreamSocketOptionsFilterState::key(),
                                 std::make_unique<Network::UpstreamSocketOptionsFilterState>(),
                                 StreamInfo::FilterState::LifeSpan::Connection);
          }
          filter_state
              .getDataMutable<Network::UpstreamSocketOptionsFilterState>(
                  Network::UpstreamSocketOptionsFilterState::key())
              ->addOption(
                  Network::SocketOptionFactory::buildWFPRedirectRecordsOptions(*redirect_records));
        }
      }
#endif
      ENVOY_LOG(debug, "original_dst: set destination to {}", original_local_address->asString());

      // Restore the local address to the original one.
      socket.connectionInfoProvider().restoreLocalAddress(original_local_address);
    }
    // The port can be translated outside of this network namespace, e.g. by a Kubernetes Service
    // mapping port 443 to a container port 10443, where SO_ORIGINAL_DST cannot see it.
    const auto* local_port = cb.filterState().getDataReadOnly<StreamInfo::UInt32Accessor>(
        FilterNames::get().LocalPortFilterStateKey);
    if (local_port != nullptr) {
      const uint32_t port = local_port->value();
      const Network::Address::InstanceConstSharedPtr current_address =
          socket.connectionInfoProvider().localAddress();
      // Another factory, e.g. one picked with set_filter_state's factory_key, can store a value
      // that the local_port factory would reject.
      if (port == 0 || port > 65535) {
        ENVOY_LOG(debug, "original_dst: ignoring invalid destination port {} from filter state",
                  port);
      } else if (port != current_address->ip()->port()) {
        // Only restore a different address: a restored address makes a listener with
        // use_original_dst look for a listener to hand the connection to, which can be itself.
        ENVOY_LOG(debug, "original_dst: set destination port from filter state to {}", port);
        socket.connectionInfoProvider().restoreLocalAddress(
            Network::Utility::getAddressWithPort(*current_address, port));
      }
    }
    break;
  }
  case Network::Address::Type::EnvoyInternal: {
    const auto& local_value = Config::Metadata::metadataValue(
        &cb.dynamicMetadata(), FilterNames::get().Name, FilterNames::get().LocalField);
    if (local_value.has_string_value()) {
      const auto local_address = Envoy::Network::Utility::parseInternetAddressAndPortNoThrow(
          local_value.string_value(), /*v6only=*/false);
      if (local_address) {
        ENVOY_LOG_MISC(debug, "original_dst: set destination from metadata to {}",
                       local_address->asString());
        socket.connectionInfoProvider().restoreLocalAddress(local_address);
      } else {
        ENVOY_LOG_MISC(debug, "original_dst: failed to parse address: {}",
                       local_value.DebugString());
      }
    } else {
      const auto* local_object = cb.filterState().getDataReadOnly<Network::AddressObject>(
          FilterNames::get().LocalFilterStateKey);
      if (local_object && local_object->address()) {
        ENVOY_LOG_MISC(debug, "original_dst: set destination from filter state to {}",
                       local_object->address()->asString());
        socket.connectionInfoProvider().restoreLocalAddress(local_object->address());
      }
    }
    const auto* remote_object = cb.filterState().getDataReadOnly<Network::AddressObject>(
        FilterNames::get().RemoteFilterStateKey);
    if (remote_object && remote_object->address()) {
      ENVOY_LOG_MISC(debug, "original_dst: set source from filter state to {}",
                     remote_object->address()->asString());
      socket.connectionInfoProvider().setRemoteAddress(remote_object->address());
    }
    break;
  }
  default:
    break;
  }

  return Network::FilterStatus::Continue;
}

} // namespace OriginalDst
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy
