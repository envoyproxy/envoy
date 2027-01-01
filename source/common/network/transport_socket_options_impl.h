#pragma once

#include "envoy/common/optref.h"
#include "envoy/network/proxy_protocol.h"
#include "envoy/network/transport_socket.h"
#include "envoy/stream_info/filter_state.h"

namespace Envoy {
namespace Network {

// A wrapper around another TransportSocketOptions that overrides the ALPN fallback.
class AlpnDecoratingTransportSocketOptions : public TransportSocketOptions {
public:
  AlpnDecoratingTransportSocketOptions(std::vector<std::string>&& alpn,
                                       TransportSocketOptionsConstSharedPtr inner_options)
      : alpn_fallback_(std::move(alpn)), inner_options_(std::move(inner_options)) {}
  // Network::TransportSocketOptions
  const std::optional<std::string>& serverNameOverride() const override {
    return inner_options_->serverNameOverride();
  }
  const std::vector<std::string>& verifySubjectAltNameListOverride() const override {
    return inner_options_->verifySubjectAltNameListOverride();
  }
  const std::vector<std::string>& applicationProtocolListOverride() const override {
    return inner_options_->applicationProtocolListOverride();
  }
  const std::vector<std::string>& applicationProtocolFallback() const override {
    return alpn_fallback_;
  }
  std::optional<Network::ProxyProtocolData> proxyProtocolOptions() const override {
    return inner_options_->proxyProtocolOptions();
  }
  OptRef<const Http11ProxyInfo> http11ProxyInfo() const override {
    return inner_options_->http11ProxyInfo();
  }
  Address::InstanceConstSharedPtr peerAddressOverride() const override {
    return inner_options_->peerAddressOverride();
  }
  const StreamInfo::FilterState::Objects& downstreamSharedFilterStateObjects() const override {
    return inner_options_->downstreamSharedFilterStateObjects();
  }

private:
  const std::vector<std::string> alpn_fallback_;
  const TransportSocketOptionsConstSharedPtr inner_options_;
};

class TransportSocketOptionsImpl : public TransportSocketOptions {
public:
  TransportSocketOptionsImpl(
      absl::string_view override_server_name = "",
      std::vector<std::string>&& override_verify_san_list = {},
      std::vector<std::string>&& override_alpn = {}, std::vector<std::string>&& fallback_alpn = {},
      std::optional<Network::ProxyProtocolData> proxy_proto_options = std::nullopt,
      StreamInfo::FilterState::ObjectsPtr filter_state_objects =
          std::make_unique<StreamInfo::FilterState::Objects>(),
      std::unique_ptr<const Http11ProxyInfo>&& proxy_info = nullptr)
      : override_server_name_(override_server_name.empty()
                                  ? std::nullopt
                                  : std::optional<std::string>(override_server_name)),
        override_verify_san_list_{std::move(override_verify_san_list)},
        override_alpn_list_{std::move(override_alpn)}, alpn_fallback_{std::move(fallback_alpn)},
        proxy_protocol_options_(proxy_proto_options),
        filter_state_objects_(std::move(filter_state_objects)), proxy_info_(std::move(proxy_info)) {
  }

  // Network::TransportSocketOptions
  const std::optional<std::string>& serverNameOverride() const override {
    return override_server_name_;
  }
  const std::vector<std::string>& verifySubjectAltNameListOverride() const override {
    return override_verify_san_list_;
  }
  const std::vector<std::string>& applicationProtocolListOverride() const override {
    return override_alpn_list_;
  }
  const std::vector<std::string>& applicationProtocolFallback() const override {
    return alpn_fallback_;
  }
  std::optional<Network::ProxyProtocolData> proxyProtocolOptions() const override {
    return proxy_protocol_options_;
  }
  OptRef<const Http11ProxyInfo> http11ProxyInfo() const override {
    if (!proxy_info_) {
      return {};
    }
    return {*proxy_info_};
  }
  const StreamInfo::FilterState::Objects& downstreamSharedFilterStateObjects() const override {
    return *filter_state_objects_;
  }

private:
  const std::optional<std::string> override_server_name_;
  const std::vector<std::string> override_verify_san_list_;
  const std::vector<std::string> override_alpn_list_;
  const std::vector<std::string> alpn_fallback_;
  const std::optional<Network::ProxyProtocolData> proxy_protocol_options_;
  const StreamInfo::FilterState::ObjectsPtr filter_state_objects_;
  const StreamInfo::FilterStateSharedPtr filter_state_;
  std::unique_ptr<const Http11ProxyInfo> proxy_info_;
};

class TransportSocketOptionsUtility {
public:
  /**
   * Construct TransportSocketOptions from StreamInfo::FilterState, using UpstreamServerName
   * and ApplicationProtocols key in the filter state.
   * @returns TransportSocketOptionsConstSharedPtr a shared pointer to the transport socket options,
   * nullptr if nothing is in the filter state.
   */
  static TransportSocketOptionsConstSharedPtr
  fromFilterState(const StreamInfo::FilterState& stream_info);

  /**
   * @return options that report peer_address as the peer address override. When peer_address is
   * the host's own address and options has no override, returns options without a copy, so that a
   * connection to the host's address allocates nothing.
   */
  static TransportSocketOptionsConstSharedPtr
  withPeerAddress(TransportSocketOptionsConstSharedPtr options,
                  const Address::InstanceConstSharedPtr& peer_address,
                  const Address::InstanceConstSharedPtr& host_address);
};

class CommonUpstreamTransportSocketFactory : public UpstreamTransportSocketFactory {
public:
  /**
   * Compute the generic hash key from the transport socket options.
   */
  void hashKey(std::vector<uint8_t>& key,
               TransportSocketOptionsConstSharedPtr options) const override;
};

// A wrapper around another TransportSocketOptions that overrides the server name (SNI / target
// name).
class ServerNameDecoratingTransportSocketOptions : public TransportSocketOptions {
public:
  ServerNameDecoratingTransportSocketOptions(absl::string_view server_name,
                                             TransportSocketOptionsConstSharedPtr inner_options)
      : server_name_(server_name.empty() ? std::nullopt : std::optional<std::string>(server_name)),
        inner_options_(inner_options ? std::move(inner_options)
                                     : std::make_shared<TransportSocketOptionsImpl>()) {}

  // Network::TransportSocketOptions
  // Stored as std::optional<std::string> to safely return a const reference.
  const std::optional<std::string>& serverNameOverride() const override { return server_name_; }
  const std::vector<std::string>& verifySubjectAltNameListOverride() const override {
    return inner_options_->verifySubjectAltNameListOverride();
  }
  const std::vector<std::string>& applicationProtocolListOverride() const override {
    return inner_options_->applicationProtocolListOverride();
  }
  const std::vector<std::string>& applicationProtocolFallback() const override {
    return inner_options_->applicationProtocolFallback();
  }
  std::optional<Network::ProxyProtocolData> proxyProtocolOptions() const override {
    return inner_options_->proxyProtocolOptions();
  }
  OptRef<const Http11ProxyInfo> http11ProxyInfo() const override {
    return inner_options_->http11ProxyInfo();
  }
  Address::InstanceConstSharedPtr peerAddressOverride() const override {
    return inner_options_->peerAddressOverride();
  }
  const StreamInfo::FilterState::Objects& downstreamSharedFilterStateObjects() const override {
    return inner_options_->downstreamSharedFilterStateObjects();
  }

private:
  const std::optional<std::string> server_name_;
  const TransportSocketOptionsConstSharedPtr inner_options_;
};

// A wrapper around another TransportSocketOptions that overrides the peer address.
class PeerAddressDecoratingTransportSocketOptions : public TransportSocketOptions {
public:
  PeerAddressDecoratingTransportSocketOptions(Address::InstanceConstSharedPtr peer_address,
                                              TransportSocketOptionsConstSharedPtr inner_options)
      : peer_address_(std::move(peer_address)),
        inner_options_(inner_options ? std::move(inner_options)
                                     : std::make_shared<TransportSocketOptionsImpl>()) {}

  // Network::TransportSocketOptions
  const std::optional<std::string>& serverNameOverride() const override {
    return inner_options_->serverNameOverride();
  }
  const std::vector<std::string>& verifySubjectAltNameListOverride() const override {
    return inner_options_->verifySubjectAltNameListOverride();
  }
  const std::vector<std::string>& applicationProtocolListOverride() const override {
    return inner_options_->applicationProtocolListOverride();
  }
  const std::vector<std::string>& applicationProtocolFallback() const override {
    return inner_options_->applicationProtocolFallback();
  }
  std::optional<Network::ProxyProtocolData> proxyProtocolOptions() const override {
    return inner_options_->proxyProtocolOptions();
  }
  OptRef<const Http11ProxyInfo> http11ProxyInfo() const override {
    return inner_options_->http11ProxyInfo();
  }
  Address::InstanceConstSharedPtr peerAddressOverride() const override { return peer_address_; }
  const StreamInfo::FilterState::Objects& downstreamSharedFilterStateObjects() const override {
    return inner_options_->downstreamSharedFilterStateObjects();
  }

private:
  const Address::InstanceConstSharedPtr peer_address_;
  const TransportSocketOptionsConstSharedPtr inner_options_;
};

class Http11ProxyDecoratingTransportSocketOptions : public TransportSocketOptions {
public:
  Http11ProxyDecoratingTransportSocketOptions(Http11ProxyInfo proxy_info,
                                              TransportSocketOptionsConstSharedPtr inner_options)
      : proxy_info_(std::move(proxy_info)),
        inner_options_(inner_options ? std::move(inner_options)
                                     : std::make_shared<TransportSocketOptionsImpl>()) {}

  const std::optional<std::string>& serverNameOverride() const override {
    return inner_options_->serverNameOverride();
  }
  const std::vector<std::string>& verifySubjectAltNameListOverride() const override {
    return inner_options_->verifySubjectAltNameListOverride();
  }
  const std::vector<std::string>& applicationProtocolListOverride() const override {
    return inner_options_->applicationProtocolListOverride();
  }
  const std::vector<std::string>& applicationProtocolFallback() const override {
    return inner_options_->applicationProtocolFallback();
  }
  std::optional<Network::ProxyProtocolData> proxyProtocolOptions() const override {
    return inner_options_->proxyProtocolOptions();
  }
  OptRef<const Http11ProxyInfo> http11ProxyInfo() const override { return {proxy_info_}; }
  Address::InstanceConstSharedPtr peerAddressOverride() const override {
    return inner_options_->peerAddressOverride();
  }
  const StreamInfo::FilterState::Objects& downstreamSharedFilterStateObjects() const override {
    return inner_options_->downstreamSharedFilterStateObjects();
  }

private:
  const Http11ProxyInfo proxy_info_;
  const TransportSocketOptionsConstSharedPtr inner_options_;
};

} // namespace Network
} // namespace Envoy
