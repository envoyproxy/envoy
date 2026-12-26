#pragma once

#include <memory>
#include <string>
#include <utility>

#include "envoy/server/config_tracker.h"

#include "absl/container/node_hash_map.h"
#include "gmock/gmock.h"

namespace Envoy {
namespace Server {
class MockConfigTracker : public ConfigTracker {
public:
  MockConfigTracker();
  ~MockConfigTracker() override;

  struct MockEntryOwner : public EntryOwner {
    MockEntryOwner() = default;
    MockEntryOwner(absl::node_hash_map<std::string, Cb>* callbacks, std::string key,
                   std::weak_ptr<bool> tracker_alive)
        : callbacks_(callbacks), key_(std::move(key)), tracker_alive_(std::move(tracker_alive)) {}
    ~MockEntryOwner() override {
      if (callbacks_ != nullptr && !tracker_alive_.expired()) {
        callbacks_->erase(key_);
      }
    }

  private:
    absl::node_hash_map<std::string, Cb>* callbacks_{nullptr};
    std::string key_;
    std::weak_ptr<bool> tracker_alive_;
  };

  MOCK_METHOD(EntryOwner*, add_, (std::string, Cb));

  // Server::ConfigTracker
  MOCK_METHOD(const CbsMap&, getCallbacksMap, (), (const));
  EntryOwnerPtr add(const std::string& key, Cb callback) override {
    return EntryOwnerPtr{add_(key, std::move(callback))};
  }

  absl::node_hash_map<std::string, Cb> config_tracker_callbacks_;

private:
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};
} // namespace Server
} // namespace Envoy
