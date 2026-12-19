#pragma once

#include "envoy/server/listener_manager.h"

#include "gmock/gmock.h"

namespace Envoy {
namespace Server {
class MockListenerManager : public ListenerManager {
public:
  MockListenerManager();
  ~MockListenerManager() override;

  MOCK_METHOD(absl::StatusOr<bool>, addOrUpdateListener,
              (const envoy::config::listener::v3::Listener& config, const std::string& version_info,
               bool modifiable));
  MOCK_METHOD(void, createLdsApi,
              (const envoy::config::core::v3::ConfigSource& lds_config,
               const xds::core::v3::ResourceLocator*));
  MOCK_METHOD(std::vector<std::reference_wrapper<Network::ListenerConfig>>, listeners,
              (ListenerState state));
  MOCK_METHOD(uint64_t, numConnections, (), (const));
  MOCK_METHOD(bool, removeListener, (const std::string& listener_name));
  MOCK_METHOD(absl::Status, startWorkers,
              (OptRef<GuardDog> guard_dog, std::function<void()> callback));
  MOCK_METHOD(void, stopListeners,
              (StopListenersType listeners_type,
               const Network::ExtraShutdownListenerOptions& options,
               std::function<void()> completion));
  MOCK_METHOD(void, onServerDrainStart,
              (Network::DrainDirection direction, Network::ConnectionDrainEvent drain_event));
  MOCK_METHOD(void, stopWorkers, ());
  MOCK_METHOD(void, beginListenerUpdate, ());
  MOCK_METHOD(void, endListenerUpdate, (ListenerManager::FailureStates&&));
  using ListenerManager::apiListener;
  MOCK_METHOD(ApiListenerOptRef, apiListener, ());
  MOCK_METHOD(bool, isWorkerStarted, ());

  ListenerUpdateCallbacksHandlePtr
  addListenerUpdateCallbacks(ListenerUpdateCallbacks& callbacks) override {
    return ListenerUpdateCallbacksHandlePtr{addListenerUpdateCallbacks_(callbacks)};
  }
  MOCK_METHOD(ListenerUpdateCallbacksHandle*, addListenerUpdateCallbacks_,
              (ListenerUpdateCallbacks & callbacks));
  MOCK_METHOD(absl::StatusOr<bool>, addOrUpdateFilterChain,
              (const envoy::config::listener::v3::FilterChain& filter_chain));
  MOCK_METHOD(bool, removeFilterChain, (absl::string_view name));
};
} // namespace Server
} // namespace Envoy
